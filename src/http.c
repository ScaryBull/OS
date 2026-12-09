#include "http.h"
#include "net.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

ssize_t http_read_request(int client_fd, char *buf, size_t buf_size) {
    if (buf_size < 5) {
        return -1;
    }

    size_t total = 0;
    while (total < buf_size - 1) {
        ssize_t n = recv(client_fd, buf + total, buf_size - 1 - total, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return HTTP_READ_TIMEOUT;
            }
            return -1;
        }
        if (n == 0) {
            if (total == 0) {
                return 0;
            }
            break;
        }

        total += (size_t)n;
        buf[total] = '\0';

        if (strstr(buf, "\r\n\r\n") != NULL || strstr(buf, "\n\n") != NULL) {
            return (ssize_t)total;
        }
    }

    if (strstr(buf, "\r\n\r\n") != NULL || strstr(buf, "\n\n") != NULL) {
        return (ssize_t)total;
    }

    return -1;
}

static int parse_host_port(const char *authority, size_t auth_len,
                           char *host_out, size_t host_size,
                           char *port_out, size_t port_size) {
    if (auth_len == 0) {
        return -1;
    }

    const char *colon = memchr(authority, ':', auth_len);
    size_t host_len = colon ? (size_t)(colon - authority) : auth_len;

    if (host_len == 0 || host_len >= host_size) {
        return -1;
    }
    memcpy(host_out, authority, host_len);
    host_out[host_len] = '\0';

    if (colon != NULL) {
        size_t port_len = auth_len - host_len - 1;
        if (port_len == 0 || port_len >= port_size) {
            return -1;
        }
        for (size_t i = 0; i < port_len; i++) {
            if (!isdigit((unsigned char)colon[1 + i])) {
                return -1;
            }
        }
        memcpy(port_out, colon + 1, port_len);
        port_out[port_len] = '\0';

        long port_num = strtol(port_out, NULL, 10);
        if (port_num <= 0 || port_num > 65535) {
            return -1;
        }
    } else {
        snprintf(port_out, port_size, "80");
    }

    return 0;
}

static int extract_host_header(const char *raw_req, char *out, size_t out_size) {
    const char *line = strstr(raw_req, "\n");
    while (line != NULL) {
        line++; /* move past '\n' */
        if (*line == '\r' || *line == '\n' || *line == '\0') {
            break;
        }
        if (strncasecmp(line, "Host:", 5) == 0) {
            const char *val = line + 5;
            while (*val == ' ' || *val == '\t') {
                val++;
            }
            const char *end = val;
            while (*end != '\0' && *end != '\r' && *end != '\n') {
                end++;
            }
            while (end > val && (end[-1] == ' ' || end[-1] == '\t')) {
                end--;
            }
            size_t len = (size_t)(end - val);
            if (len == 0 || len >= out_size) {
                return -1;
            }
            memcpy(out, val, len);
            out[len] = '\0';
            return 0;
        }
        line = strstr(line, "\n");
    }
    return -1;
}

HttpParseStatus http_parse_request(const char *raw_req, HttpRequest *req) {
    if (raw_req == NULL || req == NULL) {
        return HTTP_PARSE_BAD_REQUEST;
    }
    memset(req, 0, sizeof(*req));

    /* Find end of request line */
    const char *line_end = strstr(raw_req, "\r\n");
    if (line_end == NULL) {
        line_end = strchr(raw_req, '\n');
    }
    if (line_end == NULL) {
        return HTTP_PARSE_BAD_REQUEST;
    }

    size_t line_len = (size_t)(line_end - raw_req);
    if (line_len == 0 || line_len >= HTTP_MAX_REQUEST_SIZE) {
        return HTTP_PARSE_BAD_REQUEST;
    }

    char line[HTTP_MAX_REQUEST_SIZE];
    memcpy(line, raw_req, line_len);
    line[line_len] = '\0';

    /* Split into METHOD, URI, VERSION */
    char *sp1 = strchr(line, ' ');
    if (sp1 == NULL) {
        return HTTP_PARSE_BAD_REQUEST;
    }
    *sp1 = '\0';

    char *uri = sp1 + 1;
    while (*uri == ' ') {
        uri++;
    }
    char *sp2 = strchr(uri, ' ');
    if (sp2 == NULL) {
        return HTTP_PARSE_BAD_REQUEST;
    }
    *sp2 = '\0';

    char *version = sp2 + 1;
    while (*version == ' ') {
        version++;
    }
    if (*version == '\0') {
        return HTTP_PARSE_BAD_REQUEST;
    }

    /* Validate method */
    size_t method_len = strlen(line);
    if (method_len >= sizeof(req->method)) {
        return HTTP_PARSE_BAD_REQUEST;
    }
    memcpy(req->method, line, method_len + 1);

    if (strcmp(req->method, "GET") != 0) {
        return HTTP_PARSE_METHOD_NOT_ALLOWED;
    }

    /* Validate HTTP version (accept 1.0 and 1.1, forward as 1.0) */
    if (strcmp(version, "HTTP/1.0") != 0 && strcmp(version, "HTTP/1.1") != 0) {
        return HTTP_PARSE_VERSION_NOT_SUPPORTED;
    }

    /* Parse URI */
    if (strncasecmp(uri, "http://", 7) == 0) {
        const char *authority = uri + 7;
        const char *slash = strchr(authority, '/');
        size_t auth_len = slash ? (size_t)(slash - authority) : strlen(authority);

        if (parse_host_port(authority, auth_len,
                            req->host, sizeof(req->host),
                            req->port, sizeof(req->port)) != 0) {
            return HTTP_PARSE_BAD_REQUEST;
        }

        const char *path = slash ? slash : "/";
        size_t path_len = strlen(path);
        if (path_len >= sizeof(req->path)) {
            return HTTP_PARSE_URI_TOO_LONG;
        }
        memcpy(req->path, path, path_len + 1);
    } else if (uri[0] == '/') {
        /* Fallback for origin-form requests with Host header */
        char host_hdr[HTTP_MAX_HOST_LEN + HTTP_MAX_PORT_LEN];
        if (extract_host_header(raw_req, host_hdr, sizeof(host_hdr)) != 0) {
            return HTTP_PARSE_BAD_REQUEST;
        }
        if (parse_host_port(host_hdr, strlen(host_hdr),
                            req->host, sizeof(req->host),
                            req->port, sizeof(req->port)) != 0) {
            return HTTP_PARSE_BAD_REQUEST;
        }
        size_t uri_len = strlen(uri);
        if (uri_len >= sizeof(req->path)) {
            return HTTP_PARSE_URI_TOO_LONG;
        }
        memcpy(req->path, uri, uri_len + 1);
    } else {
        return HTTP_PARSE_BAD_REQUEST;
    }

    /* Build canonical URL */
    int n;
    if (strcmp(req->port, "80") == 0) {
        n = snprintf(req->url, sizeof(req->url), "http://%s%s", req->host, req->path);
    } else {
        n = snprintf(req->url, sizeof(req->url), "http://%s:%s%s", req->host, req->port, req->path);
    }
    if (n < 0 || (size_t)n >= sizeof(req->url)) {
        return HTTP_PARSE_URI_TOO_LONG;
    }

    return HTTP_PARSE_OK;
}

int http_build_origin_request(const HttpRequest *req, char *out_buf, size_t out_size) {
    int n;
    if (strcmp(req->port, "80") == 0) {
        n = snprintf(out_buf, out_size,
                     "GET %s HTTP/1.0\r\n"
                     "Host: %s\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     req->path, req->host);
    } else {
        n = snprintf(out_buf, out_size,
                     "GET %s HTTP/1.0\r\n"
                     "Host: %s:%s\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     req->path, req->host, req->port);
    }

    if (n < 0 || (size_t)n >= out_size) {
        return -1;
    }
    return n;
}

int http_parse_response_status(const char *buf, size_t len) {
    if (buf == NULL || len == 0) {
        return 0;
    }

    const char *nl = memchr(buf, '\n', len);
    if (nl == NULL) {
        return (len >= 128) ? -1 : 0; /* Need more bytes unless line is abnormally long */
    }

    size_t line_len = (size_t)(nl - buf);
    if (line_len < 12) { /* Minimum: "HTTP/1.0 200" */
        return -1;
    }
    if (strncasecmp(buf, "HTTP/", 5) != 0) {
        return -1;
    }

    const char *sp = memchr(buf, ' ', line_len);
    if (sp == NULL) {
        return -1;
    }
    while (sp < buf + line_len && *sp == ' ') {
        sp++;
    }
    if (buf + line_len - sp < 3 ||
        !isdigit((unsigned char)sp[0]) ||
        !isdigit((unsigned char)sp[1]) ||
        !isdigit((unsigned char)sp[2])) {
        return -1;
    }

    int code = (sp[0] - '0') * 100 + (sp[1] - '0') * 10 + (sp[2] - '0');
    if (code < 100 || code > 599) {
        return -1;
    }
    return code;
}

void http_send_error(int client_fd, int status_code, const char *reason) {
    char body[256];
    int body_len = snprintf(body, sizeof(body), "%d %s\n", status_code, reason);
    if (body_len < 0) {
        return;
    }

    char response[512];
    int resp_len = snprintf(response, sizeof(response),
                            "HTTP/1.0 %d %s\r\n"
                            "Content-Type: text/plain\r\n"
                            "Content-Length: %d\r\n"
                            "Connection: close\r\n"
                            "\r\n"
                            "%s",
                            status_code, reason, body_len, body);
    if (resp_len > 0 && (size_t)resp_len < sizeof(response)) {
        send_all(client_fd, response, (size_t)resp_len);
    }
}
