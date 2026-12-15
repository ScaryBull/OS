#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>
#include <sys/types.h>

#define HTTP_MAX_REQUEST_SIZE 8192
#define HTTP_MAX_METHOD_LEN   16
#define HTTP_MAX_HOST_LEN     256
#define HTTP_MAX_PORT_LEN     16
#define HTTP_MAX_PATH_LEN     2048
#define HTTP_MAX_URL_LEN      2560

typedef enum {
    HTTP_PARSE_OK = 0,
    HTTP_PARSE_BAD_REQUEST,
    HTTP_PARSE_METHOD_NOT_ALLOWED,
    HTTP_PARSE_URI_TOO_LONG,
    HTTP_PARSE_VERSION_NOT_SUPPORTED
} HttpParseStatus;

typedef struct {
    char method[HTTP_MAX_METHOD_LEN];
    char host[HTTP_MAX_HOST_LEN];
    char port[HTTP_MAX_PORT_LEN];
    char path[HTTP_MAX_PATH_LEN];
    char url[HTTP_MAX_URL_LEN]; /* Canonical URL (will be used as cache key) */
} HttpRequest;

#define HTTP_READ_TIMEOUT     (-2)

/*
 * Reads raw HTTP request headers from client_fd until "\r\n\r\n".
 * Returns number of bytes read on success, 0 on clean EOF,
 * HTTP_READ_TIMEOUT on socket timeout, or -1 on error / overflow.
 */
ssize_t http_read_request(int client_fd, char *buf, size_t buf_size);

/*
 * Parses an HTTP/1.0 (or HTTP/1.1 downgraded to 1.0) proxy request.
 */
HttpParseStatus http_parse_request(const char *raw_req, HttpRequest *req);

/*
 * Builds an HTTP/1.0 request suitable for forwarding to the origin server.
 * Returns length written (excluding NUL) on success, or -1 if buffer is too small.
 */
int http_build_origin_request(const HttpRequest *req, char *out_buf, size_t out_size);

/*
 * Parses the HTTP status code from the start of a response buffer
 * (e.g., "HTTP/1.0 200 OK\r\n" -> 200).
 * Returns status code (100..599) on success, 0 if status line is incomplete,
 * or -1 if malformed.
 */
int http_parse_response_status(const char *buf, size_t len);

/*
 * Sends a minimal HTTP/1.0 error response to client_fd.
 */
void http_send_error(int client_fd, int status_code, const char *reason);

#endif /* HTTP_H */
