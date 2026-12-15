#include "loader.h"
#include "log.h"
#include "net.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define LOADER_IO_BUFFER_SIZE 8192

typedef struct {
    Cache *cache;
    CacheEntry *entry;
    HttpRequest req;
    int timeout_sec;
} LoaderContext;

static pthread_mutex_t g_loaders_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_loaders_cond = PTHREAD_COND_INITIALIZER;
static size_t g_active_loaders = 0;

static void loader_register(void) {
    pthread_mutex_lock(&g_loaders_mutex);
    g_active_loaders++;
    pthread_mutex_unlock(&g_loaders_mutex);
}

static void loader_unregister(void) {
    pthread_mutex_lock(&g_loaders_mutex);
    if (g_active_loaders > 0) {
        g_active_loaders--;
    }
    if (g_active_loaders == 0) {
        pthread_cond_signal(&g_loaders_cond);
    }
    pthread_mutex_unlock(&g_loaders_mutex);
}

void loader_wait_all(void) {
    pthread_mutex_lock(&g_loaders_mutex);
    while (g_active_loaders > 0) {
        log_info("Waiting for %zu active loader thread(s) to finish...", g_active_loaders);
        pthread_cond_wait(&g_loaders_cond, &g_loaders_mutex);
    }
    pthread_mutex_unlock(&g_loaders_mutex);
}

static void *loader_thread_main(void *arg) {
    LoaderContext *ctx = (LoaderContext *)arg;
    Cache *cache = ctx->cache;
    CacheEntry *entry = ctx->entry;
    const HttpRequest *req = &ctx->req;

    log_info("[loader] Downloading %s from %s:%s", req->url, req->host, req->port);

    int origin_fd = connect_to_host(req->host, req->port);
    if (origin_fd < 0) {
        log_error("[loader] Failed to connect to %s:%s for %s", req->host, req->port, req->url);
        cache_entry_fail(entry);
        cache_remove(cache, entry);
        goto cleanup;
    }

    set_socket_timeout(origin_fd, ctx->timeout_sec);

    char origin_req[HTTP_MAX_REQUEST_SIZE];
    int req_len = http_build_origin_request(req, origin_req, sizeof(origin_req));
    if (req_len < 0 || send_all(origin_fd, origin_req, (size_t)req_len) != 0) {
        log_error("[loader] Failed to send HTTP request to %s:%s", req->host, req->port);
        cache_entry_fail(entry);
        cache_remove(cache, entry);
        goto cleanup;
    }

    char buf[LOADER_IO_BUFFER_SIZE];
    char status_probe[128];
    size_t probe_len = 0;
    int status_checked = 0;
    int cacheable = 1;
    size_t total_received = 0;
    int ok = 1;

    for (;;) {
        ssize_t r = recv(origin_fd, buf, sizeof(buf), 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_error("[loader] Error reading %s: %s", req->url, strerror(errno));
            ok = 0;
            break;
        }
        if (r == 0) {
            break; /* End of HTTP/1.0 response */
        }

        if (!status_checked) {
            size_t space = sizeof(status_probe) - probe_len;
            size_t to_copy = (size_t)r < space ? (size_t)r : space;
            memcpy(status_probe + probe_len, buf, to_copy);
            probe_len += to_copy;

            int http_status = http_parse_response_status(status_probe, probe_len);
            if (http_status != 0) {
                status_checked = 1;
                if (http_status != 200) {
                    cacheable = 0;
                    log_info("[loader] Status %d for %s — streaming without caching",
                             http_status, req->url);
                    cache_remove(cache, entry);
                }
            }
        }

        if (cache_entry_append(entry, buf, (size_t)r) != 0) {
            log_error("[loader] Failed to append %zd bytes to cache for %s", r, req->url);
            ok = 0;
            break;
        }
        cache_account_bytes(cache, entry, (size_t)r);
        total_received += (size_t)r;
    }

    if (ok && total_received > 0) {
        if (!status_checked) {
            /* Response did not contain a valid HTTP status line — do not keep in cache */
            cacheable = 0;
            cache_remove(cache, entry);
        }
        cache_entry_finish(entry);
        if (cacheable) {
            log_info("[loader] Cached %s (%zu bytes)", req->url, total_received);
        } else {
            log_info("[loader] Finished non-cacheable %s (%zu bytes)", req->url, total_received);
        }
    } else {
        if (ok && total_received == 0) {
            log_error("[loader] Empty response from %s:%s for %s", req->host, req->port, req->url);
        }
        cache_entry_fail(entry);
        cache_remove(cache, entry);
    }

cleanup:
    if (origin_fd >= 0) {
        close(origin_fd);
    }
    cache_entry_release(entry);
    free(ctx);
    loader_unregister();
    return NULL;
}

int loader_start(Cache *cache, CacheEntry *entry, const HttpRequest *req, int timeout_sec) {
    LoaderContext *ctx = malloc(sizeof(*ctx));
    if (ctx == NULL) {
        cache_entry_fail(entry);
        cache_remove(cache, entry);
        return -1;
    }

    ctx->cache = cache;
    ctx->entry = entry;
    ctx->req = *req;
    ctx->timeout_sec = timeout_sec;

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0 ||
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
        free(ctx);
        cache_entry_fail(entry);
        cache_remove(cache, entry);
        return -1;
    }

    cache_entry_retain(entry);
    loader_register();

    pthread_t tid;
    int rc = pthread_create(&tid, &attr, loader_thread_main, ctx);
    pthread_attr_destroy(&attr);

    if (rc != 0) {
        log_error("[loader] pthread_create() failed: %s", strerror(rc));
        loader_unregister();
        cache_entry_fail(entry);
        cache_remove(cache, entry);
        cache_entry_release(entry);
        free(ctx);
        return -1;
    }

    return 0;
}
