#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

int raise_fd_limit(int target_fds) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return -1;
    if (rl.rlim_cur < (rlim_t)target_fds) {
        rlim_t desired = (rlim_t)target_fds;
        if (rl.rlim_max != RLIM_INFINITY && desired > rl.rlim_max) {
            desired = rl.rlim_max;
        }
        rl.rlim_cur = desired;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return -1;
    return (int)rl.rlim_cur;
}

/* Read exact 'count' bytes from TCP stream; handles partial reads & EINTR */
ssize_t read_n(int fd, void *buf, size_t count) {
    uint8_t *ptr = (uint8_t *)buf;
    size_t left = count;

    while (left > 0) {
        ssize_t n = recv(fd, ptr, left, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1; /* Timeout (EAGAIN/EWOULDBLOCK) or socket error */
        }
        if (n == 0) {
            /* Clean EOF if no bytes read yet; error if truncated mid-packet */
            return (left == count) ? 0 : -1;
        }
        ptr  += n;
        left -= (size_t)n;
    }
    return (ssize_t)count;
}

/* Write exact 'count' bytes to TCP stream; MSG_NOSIGNAL avoids SIGPIPE crash */
ssize_t write_n(int fd, const void *buf, size_t count) {
    const uint8_t *ptr = (const uint8_t *)buf;
    size_t left = count;

    while (left > 0) {
        ssize_t n = send(fd, ptr, left, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ptr  += n;
        left -= (size_t)n;
    }
    return (ssize_t)count;
}

int set_tcp_nodelay(int fd) {
    int flag = 1;
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));
}

int set_socket_timeout(int fd, int timeout_sec) {
    struct timeval tv;
    tv.tv_sec  = timeout_sec;
    tv.tv_usec = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) return -1;
    return 0;
}

int create_listen_socket(int port, int nonblocking) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (nonblocking) {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 4096) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int connect_to_server(const char *host, int port) {
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints, *res = NULL, *rp = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host, port_str, &hints, &res) != 0) return -1;

    int fd = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        for (int attempt = 0; attempt < 3; attempt++) {
            fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
            if (fd < 0) break;
            if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
            int err = errno;
            close(fd);
            fd = -1;
            if (err == EAGAIN || err == EINTR || err == EADDRNOTAVAIL) {
                usleep(5000);
                continue;
            }
            break;
        }
        if (fd >= 0) break;
    }
    freeaddrinfo(res);

    if (fd >= 0) {
        set_tcp_nodelay(fd);
    }
    return fd;
}

uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}
