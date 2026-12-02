#ifndef NET_H
#define NET_H

#include <stddef.h>

/*
 * Creates, binds, and listens on a TCP IPv4 socket on the given port.
 * Returns the listening file descriptor on success, or -1 on error.
 */
int create_listen_socket(int port);

/*
 * Resolves host:port using thread-safe getaddrinfo() and establishes a TCP connection.
 * Returns the connected socket file descriptor on success, or -1 on error.
 */
int connect_to_host(const char *host, const char *port);

/*
 * Sends exactly len bytes to fd, handling partial writes and EINTR.
 * Returns 0 on success, or -1 on error.
 */
int send_all(int fd, const void *buf, size_t len);

#endif /* NET_H */
