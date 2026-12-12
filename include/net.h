#ifndef TURF_NET_H
#define TURF_NET_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Reliable TCP stream I/O handling partial reads/writes and EINTR */
ssize_t read_n(int fd, void *buf, size_t count);
ssize_t write_n(int fd, const void *buf, size_t count);

/* Socket & OS resource helpers */
int raise_fd_limit(int target_fds);
int create_listen_socket(int port, int nonblocking);
int connect_to_server(const char *host, int port);
int set_socket_timeout(int fd, int timeout_sec);
int set_tcp_nodelay(int fd);

/* Monotonic clock in milliseconds */
uint64_t now_ms(void);

#endif /* TURF_NET_H */
