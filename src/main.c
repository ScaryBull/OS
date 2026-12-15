#include "cache.h"
#include "http.h"
#include "loader.h"
#include "log.h"
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEFAULT_PORT       80
#define IO_BUFFER_SIZE     8192
#define SOCKET_TIMEOUT_SEC 15

typedef struct {
    int client_fd;
    unsigned long client_id;
    char client_ip[INET_ADDRSTRLEN];
} ClientContext;

static volatile sig_atomic_t g_running = 1;
static Cache g_cache;

static pthread_mutex_t g_clients_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_clients_cond = PTHREAD_COND_INITIALIZER;
static size_t g_active_clients = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void client_register(void) {
    pthread_mutex_lock(&g_clients_mutex);
    g_active_clients++;
    pthread_mutex_unlock(&g_clients_mutex);
}

static void client_unregister(void) {
    pthread_mutex_lock(&g_clients_mutex);
    if (g_active_clients > 0) {
        g_active_clients--;
    }
    if (g_active_clients == 0) {
        pthread_cond_signal(&g_clients_cond);
    }
    pthread_mutex_unlock(&g_clients_mutex);
}

static void wait_for_active_clients(void) {
    pthread_mutex_lock(&g_clients_mutex);
    while (g_active_clients > 0) {
        log_info("Waiting for %zu active client thread(s) to finish...", g_active_clients);
        pthread_cond_wait(&g_clients_cond, &g_clients_mutex);
    }
    pthread_mutex_unlock(&g_clients_mutex);
}

static void handle_client(const ClientContext *ctx) {
    int client_fd = ctx->client_fd;
    set_socket_timeout(client_fd, SOCKET_TIMEOUT_SEC);

    char raw_req[HTTP_MAX_REQUEST_SIZE];
    ssize_t n = http_read_request(client_fd, raw_req, sizeof(raw_req));
    if (n <= 0) {
        if (n == HTTP_READ_TIMEOUT) {
            log_error("[client #%lu %s] Request read timeout", ctx->client_id, ctx->client_ip);
            http_send_error(client_fd, 408, "Request Timeout");
        } else if (n < 0) {
            log_error("[client #%lu %s] Invalid or oversized HTTP request", ctx->client_id, ctx->client_ip);
            http_send_error(client_fd, 400, "Bad Request");
        }
        return;
    }

    HttpRequest req;
    HttpParseStatus status = http_parse_request(raw_req, &req);
    if (status != HTTP_PARSE_OK) {
        switch (status) {
            case HTTP_PARSE_METHOD_NOT_ALLOWED:
                log_info("[client #%lu %s] Unsupported method: %s", ctx->client_id, ctx->client_ip, req.method);
                http_send_error(client_fd, 405, "Method Not Allowed");
                break;
            case HTTP_PARSE_URI_TOO_LONG:
                http_send_error(client_fd, 414, "Request-URI Too Long");
                break;
            case HTTP_PARSE_VERSION_NOT_SUPPORTED:
                http_send_error(client_fd, 505, "HTTP Version Not Supported");
                break;
            default:
                http_send_error(client_fd, 400, "Bad Request");
                break;
        }
        return;
    }

    int is_new = 0;
    CacheEntry *entry = cache_get_or_create(&g_cache, req.url, &is_new);
    if (entry == NULL) {
        log_error("[client #%lu %s] Failed to allocate cache entry for %s",
                  ctx->client_id, ctx->client_ip, req.url);
        http_send_error(client_fd, 503, "Service Unavailable");
        return;
    }

    if (is_new) {
        log_info("[client #%lu %s] [MISS] %s %s", ctx->client_id, ctx->client_ip, req.method, req.url);
        if (loader_start(&g_cache, entry, &req, SOCKET_TIMEOUT_SEC) != 0) {
            http_send_error(client_fd, 502, "Bad Gateway");
            cache_entry_release(entry);
            return;
        }
    } else {
        log_info("[client #%lu %s] [HIT] %s %s", ctx->client_id, ctx->client_ip, req.method, req.url);
    }

    char io_buf[IO_BUFFER_SIZE];
    size_t offset = 0;
    for (;;) {
        ssize_t chunk_len = cache_entry_read_wait(entry, offset, io_buf, sizeof(io_buf));
        if (chunk_len < 0) {
            log_error("[client #%lu %s] Loader failed for %s (after %zu bytes)",
                      ctx->client_id, ctx->client_ip, req.url, offset);
            if (offset == 0) {
                http_send_error(client_fd, 502, "Bad Gateway");
            }
            cache_entry_release(entry);
            return;
        }
        if (chunk_len == 0) {
            break; /* All bytes streamed and loader finished */
        }
        if (send_all(client_fd, io_buf, (size_t)chunk_len) != 0) {
            log_info("[client #%lu %s] Client disconnected after %zu bytes",
                     ctx->client_id, ctx->client_ip, offset);
            cache_entry_release(entry);
            return;
        }
        offset += (size_t)chunk_len;
    }

    log_info("[client #%lu %s] Streamed %zu bytes for %s",
             ctx->client_id, ctx->client_ip, offset, req.url);
    cache_entry_release(entry);
}

static void *client_thread_main(void *arg) {
    ClientContext *ctx = (ClientContext *)arg;
    handle_client(ctx);
    close(ctx->client_fd);
    free(ctx);
    client_unregister();
    return NULL;
}

int main(int argc, char *argv[]) {
    int port = DEFAULT_PORT;
    size_t cache_max_bytes = CACHE_DEFAULT_MAX_BYTES;

    if (argc > 3) {
        fprintf(stderr, "Usage: %s [port] [cache_limit_mb]\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (argc >= 2) {
        char *endptr = NULL;
        long parsed = strtol(argv[1], &endptr, 10);
        if (*endptr != '\0' || parsed <= 0 || parsed > 65535) {
            fprintf(stderr, "Invalid port: %s\n", argv[1]);
            return EXIT_FAILURE;
        }
        port = (int)parsed;
    }
    if (argc == 3) {
        char *endptr = NULL;
        long mb = strtol(argv[2], &endptr, 10);
        if (*endptr != '\0' || mb <= 0 || mb > 4096) {
            fprintf(stderr, "Invalid cache_limit_mb: %s (expected 1..4096)\n", argv[2]);
            return EXIT_FAILURE;
        }
        cache_max_bytes = (size_t)mb * 1024U * 1024U;
    }

    /* Ignore SIGPIPE so client disconnects do not terminate the proxy */
    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do not restart accept() on SIGINT/SIGTERM */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (cache_init(&g_cache, cache_max_bytes) != 0) {
        log_error("Failed to initialize cache");
        return EXIT_FAILURE;
    }

    int listen_fd = create_listen_socket(port);
    if (listen_fd < 0) {
        cache_destroy(&g_cache);
        return EXIT_FAILURE;
    }

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0 ||
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
        log_error("Failed to initialize pthread attributes");
        close(listen_fd);
        cache_destroy(&g_cache);
        return EXIT_FAILURE;
    }

    log_info("Multithreaded caching HTTP/1.0 proxy listening on port %d (cache limit: %zu MiB)...",
             port, cache_max_bytes / (1024U * 1024U));

    unsigned long next_client_id = 1;
    while (g_running) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_error("accept() failed: %s", strerror(errno));
            break;
        }

        ClientContext *ctx = malloc(sizeof(*ctx));
        if (ctx == NULL) {
            log_error("Out of memory allocating ClientContext");
            http_send_error(client_fd, 503, "Service Unavailable");
            close(client_fd);
            continue;
        }

        ctx->client_fd = client_fd;
        ctx->client_id = next_client_id++;
        if (inet_ntop(AF_INET, &client_addr.sin_addr, ctx->client_ip, sizeof(ctx->client_ip)) == NULL) {
            snprintf(ctx->client_ip, sizeof(ctx->client_ip), "unknown");
        }

        client_register();
        pthread_t tid;
        int rc = pthread_create(&tid, &attr, client_thread_main, ctx);
        if (rc != 0) {
            client_unregister();
            log_error("pthread_create() failed: %s", strerror(rc));
            http_send_error(client_fd, 503, "Service Unavailable");
            close(client_fd);
            free(ctx);
        }
    }

    log_info("Shutting down proxy...");
    close(listen_fd);
    pthread_attr_destroy(&attr);
    wait_for_active_clients();
    loader_wait_all();
    cache_destroy(&g_cache);
    log_info("Proxy stopped cleanly.");
    return EXIT_SUCCESS;
}
