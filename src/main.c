#include "http.h"
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEFAULT_PORT   80
#define IO_BUFFER_SIZE 8192

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void handle_client(int client_fd, const char *client_ip) {
    char raw_req[HTTP_MAX_REQUEST_SIZE];
    ssize_t n = http_read_request(client_fd, raw_req, sizeof(raw_req));
    if (n <= 0) {
        if (n < 0) {
            http_send_error(client_fd, 400, "Bad Request");
        }
        return;
    }

    HttpRequest req;
    HttpParseStatus status = http_parse_request(raw_req, &req);
    if (status != HTTP_PARSE_OK) {
        switch (status) {
            case HTTP_PARSE_METHOD_NOT_ALLOWED:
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

    printf("[%s] %s %s\n", client_ip, req.method, req.url);
    fflush(stdout);

    int origin_fd = connect_to_host(req.host, req.port);
    if (origin_fd < 0) {
        fprintf(stderr, "[%s] Failed to connect to %s:%s\n", client_ip, req.host, req.port);
        http_send_error(client_fd, 502, "Bad Gateway");
        return;
    }

    char origin_req[HTTP_MAX_REQUEST_SIZE];
    int req_len = http_build_origin_request(&req, origin_req, sizeof(origin_req));
    if (req_len < 0 || send_all(origin_fd, origin_req, (size_t)req_len) != 0) {
        fprintf(stderr, "[%s] Failed to send request to %s:%s\n", client_ip, req.host, req.port);
        close(origin_fd);
        http_send_error(client_fd, 502, "Bad Gateway");
        return;
    }

    char io_buf[IO_BUFFER_SIZE];
    for (;;) {
        ssize_t r = recv(origin_fd, io_buf, sizeof(io_buf), 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "[%s] Error reading from %s:%s: %s\n",
                    client_ip, req.host, req.port, strerror(errno));
            break;
        }
        if (r == 0) {
            break; /* Origin closed connection (end of HTTP/1.0 response) */
        }
        if (send_all(client_fd, io_buf, (size_t)r) != 0) {
            fprintf(stderr, "[%s] Client disconnected during transfer\n", client_ip);
            break;
        }
    }

    close(origin_fd);
}

int main(int argc, char *argv[]) {
    int port = DEFAULT_PORT;

    if (argc > 2) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (argc == 2) {
        char *endptr = NULL;
        long parsed = strtol(argv[1], &endptr, 10);
        if (*endptr != '\0' || parsed <= 0 || parsed > 65535) {
            fprintf(stderr, "Invalid port: %s\n", argv[1]);
            return EXIT_FAILURE;
        }
        port = (int)parsed;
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

    int listen_fd = create_listen_socket(port);
    if (listen_fd < 0) {
        return EXIT_FAILURE;
    }

    printf("HTTP/1.0 proxy listening on port %d...\n", port);
    fflush(stdout);

    while (g_running) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            break;
        }

        char client_ip[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));

        handle_client(client_fd, client_ip);
        close(client_fd);
    }

    printf("\nShutting down proxy...\n");
    close(listen_fd);
    return EXIT_SUCCESS;
}
