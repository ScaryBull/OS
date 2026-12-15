#!/usr/bin/env bash
set -euo pipefail

PROXY_BIN="${1:-./proxy}"
PROXY_PORT=18085
ORIGIN_PORT=19005
CACHE_MB=1

PASS_COUNT=0
FAIL_COUNT=0

pass() {
    echo "  [PASS] $1"
    PASS_COUNT=$((PASS_COUNT + 1))
}

fail() {
    echo "  [FAIL] $1"
    FAIL_COUNT=$((FAIL_COUNT + 1))
}

TMPDIR_TEST=$(mktemp -d)
PROXY_LOG="$TMPDIR_TEST/proxy.log"
PY_PID=""
PROXY_PID=""

cleanup() {
    if [ -n "$PROXY_PID" ] && kill -0 "$PROXY_PID" 2>/dev/null; then
        kill -INT "$PROXY_PID" 2>/dev/null || true
        wait "$PROXY_PID" 2>/dev/null || true
    fi
    if [ -n "$PY_PID" ] && kill -0 "$PY_PID" 2>/dev/null; then
        kill "$PY_PID" 2>/dev/null || true
        wait "$PY_PID" 2>/dev/null || true
    fi
    rm -rf "$TMPDIR_TEST"
}
trap cleanup EXIT

# Start local HTTP/1.0 origin server with stats, slow endpoints, streaming, and large blobs
python3 - "$ORIGIN_PORT" << 'PYEOF' >/dev/null 2>&1 &
import sys, time, threading
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

port = int(sys.argv[1])
lock = threading.Lock()
hits = {}

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def do_GET(self):
        if self.path == "/stats":
            with lock:
                body = ("\n".join(f"{k}={v}" for k, v in sorted(hits.items())) + "\n").encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        with lock:
            hits[self.path] = hits.get(self.path, 0) + 1
            n = hits[self.path]

        if self.path == "/missing":
            body = f"Not found #{n}\n".encode()
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if self.path.startswith("/slow"):
            time.sleep(1.0)
            body = f"SLOW:{self.path}:hit#{n}\n".encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if self.path.startswith("/stream"):
            chunk = (f"STREAM-{self.path}-" * 256).encode()[:4096]
            self.send_response(200)
            self.send_header("Content-Length", str(len(chunk) * 4))
            self.end_headers()
            for i in range(4):
                try:
                    self.wfile.write(chunk)
                    self.wfile.flush()
                except BrokenPipeError:
                    return
                if i < 3:
                    time.sleep(0.5)
            return

        if self.path.startswith("/blob"):
            # ~600 KiB payload for LRU eviction test with 1 MiB cache
            body = (self.path.encode() + b"-" + b"A" * 614400)
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        body = f"OK:{self.path}:hit#{n}\n".encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass

ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
PYEOF
PY_PID=$!

"$PROXY_BIN" "$PROXY_PORT" "$CACHE_MB" > "$PROXY_LOG" 2>&1 &
PROXY_PID=$!
sleep 0.6

echo "=== Running test suite against $PROXY_BIN (port=$PROXY_PORT, cache=${CACHE_MB}MiB) ==="

# 1. Basic GET, 405, 502
CODE_405=$(curl -s --http1.0 -X POST -o /dev/null -w "%{http_code}" -x "http://127.0.0.1:$PROXY_PORT" "http://127.0.0.1:$ORIGIN_PORT/basic")
[ "$CODE_405" = "405" ] && pass "POST rejected with 405" || fail "POST expected 405, got $CODE_405"

CODE_502=$(curl -s --http1.0 -o /dev/null -w "%{http_code}" -x "http://127.0.0.1:$PROXY_PORT" "http://127.0.0.1:1/unreachable")
[ "$CODE_502" = "502" ] && pass "Unreachable origin returns 502" || fail "Unreachable expected 502, got $CODE_502"

# 2. Multithreading (4 parallel 1s requests should finish in < 2.2s)
T0=$(date +%s%3N)
PIDS=""
for i in 1 2 3 4; do
    curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" "http://127.0.0.1:$ORIGIN_PORT/slow$i" > "$TMPDIR_TEST/slow$i.out" &
    PIDS="$PIDS $!"
done
wait $PIDS
T1=$(date +%s%3N)
ELAPSED=$((T1 - T0))
[ "$ELAPSED" -lt 2500 ] && pass "4 parallel 1s requests completed in ${ELAPSED}ms" || fail "Parallel requests too slow: ${ELAPSED}ms"

# 3. Cache MISS -> Cache HIT
R1=$(curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" "http://127.0.0.1:$ORIGIN_PORT/cache_item")
R2=$(curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" "http://127.0.0.1:$ORIGIN_PORT/cache_item")
HITS_CACHE=$(curl -s "http://127.0.0.1:$ORIGIN_PORT/stats" | awk -F= '$1=="/cache_item"{print $2}')
if [ "$R1" = "$R2" ] && [ "$HITS_CACHE" = "1" ]; then
    pass "Cache MISS -> HIT served from memory (origin hits=$HITS_CACHE)"
else
    fail "Cache MISS -> HIT failed (R1=$R1 R2=$R2 hits=$HITS_CACHE)"
fi

# 4. Real-time streaming (TTFB << TOTAL) + 2 parallel clients + SHA256 match
curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" -o "$TMPDIR_TEST/s1.bin" \
    -w "%{time_starttransfer} %{time_total}" \
    "http://127.0.0.1:$ORIGIN_PORT/stream1" > "$TMPDIR_TEST/s1.time" &
P1=$!
sleep 0.3
curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" -o "$TMPDIR_TEST/s2.bin" \
    -w "%{time_starttransfer} %{time_total}" \
    "http://127.0.0.1:$ORIGIN_PORT/stream1" > "$TMPDIR_TEST/s2.time" &
P2=$!
wait "$P1" "$P2"

SHA1=$(sha256sum "$TMPDIR_TEST/s1.bin" | awk '{print $1}')
SHA2=$(sha256sum "$TMPDIR_TEST/s2.bin" | awk '{print $1}')
TTFB1=$(awk '{print $1}' "$TMPDIR_TEST/s1.time")
TOTAL1=$(awk '{print $2}' "$TMPDIR_TEST/s1.time")
HITS_STREAM=$(curl -s "http://127.0.0.1:$ORIGIN_PORT/stats" | awk -F= '$1=="/stream1"{print $2}')
STREAM_OK=$(python3 -c "print(1 if float('$TTFB1') < 0.4 and float('$TOTAL1') > 1.2 else 0)")
if [ "$SHA1" = "$SHA2" ] && [ "$HITS_STREAM" = "1" ] && [ "$STREAM_OK" = "1" ]; then
    pass "Real-time streaming verified (TTFB=${TTFB1}s, TOTAL=${TOTAL1}s, origin hits=1, SHA256 match)"
else
    fail "Streaming check failed (TTFB=$TTFB1 TOTAL=$TOTAL1 hits=$HITS_STREAM sha_eq=$([ "$SHA1" = "$SHA2" ] && echo 1 || echo 0))"
fi

# 5. Non-200 (404) not cached + client abort mid-stream
C404_1=$(curl -s --http1.0 -o /dev/null -w "%{http_code}" -x "http://127.0.0.1:$PROXY_PORT" "http://127.0.0.1:$ORIGIN_PORT/missing")
C404_2=$(curl -s --http1.0 -o /dev/null -w "%{http_code}" -x "http://127.0.0.1:$PROXY_PORT" "http://127.0.0.1:$ORIGIN_PORT/missing")
HITS_404=$(curl -s "http://127.0.0.1:$ORIGIN_PORT/stats" | awk -F= '$1=="/missing"{print $2}')
if [ "$C404_1" = "404" ] && [ "$C404_2" = "404" ] && [ "$HITS_404" = "2" ]; then
    pass "404 responses streamed without caching (origin hits=$HITS_404)"
else
    fail "404 caching check failed (codes=$C404_1/$C404_2 hits=$HITS_404)"
fi

curl -s --http1.0 --max-time 0.4 -x "http://127.0.0.1:$PROXY_PORT" -o /dev/null "http://127.0.0.1:$ORIGIN_PORT/stream_abort" || true
sleep 0.1
SIZE_B=$(curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" -o /dev/null -w "%{size_download}" "http://127.0.0.1:$ORIGIN_PORT/stream_abort")
[ "$SIZE_B" = "16384" ] && pass "Client abort mid-stream handled safely (peer received $SIZE_B bytes)" || fail "Client abort test failed (peer got $SIZE_B bytes)"

# 6. LRU Eviction test (cache limit = 1 MiB, blobs are ~600 KiB each)
curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" -o /dev/null "http://127.0.0.1:$ORIGIN_PORT/blob1"
sleep 0.1
curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" -o /dev/null "http://127.0.0.1:$ORIGIN_PORT/blob2"
sleep 0.1
# blob2 (~600 KiB) + blob1 (~600 KiB) > 1 MiB -> blob1 must have been evicted, blob2 kept!
curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" -o /dev/null "http://127.0.0.1:$ORIGIN_PORT/blob2"
curl -s --http1.0 -x "http://127.0.0.1:$PROXY_PORT" -o /dev/null "http://127.0.0.1:$ORIGIN_PORT/blob1"

HITS_BLOB1=$(curl -s "http://127.0.0.1:$ORIGIN_PORT/stats" | awk -F= '$1=="/blob1"{print $2}')
HITS_BLOB2=$(curl -s "http://127.0.0.1:$ORIGIN_PORT/stats" | awk -F= '$1=="/blob2"{print $2}')
if [ "$HITS_BLOB1" = "2" ] && [ "$HITS_BLOB2" = "1" ]; then
    pass "LRU eviction verified (/blob1 evicted -> hits=2, /blob2 kept -> hits=1)"
else
    fail "LRU eviction failed (/blob1 hits=$HITS_BLOB1, /blob2 hits=$HITS_BLOB2)"
fi

# Graceful shutdown check
kill -INT "$PROXY_PID"
wait "$PROXY_PID"
PROXY_EXIT=$?
PROXY_PID=""
[ "$PROXY_EXIT" = "0" ] && pass "Graceful SIGINT shutdown exited with code 0" || fail "SIGINT shutdown exited with code $PROXY_EXIT"

echo "=== Summary: $PASS_COUNT passed, $FAIL_COUNT failed ==="
if [ "$FAIL_COUNT" -ne 0 ]; then
    echo "--- Proxy log ---"
    cat "$PROXY_LOG"
    exit 1
fi
