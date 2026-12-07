#include "listener.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int set_nonblocking(int fd) {
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return -1;
    return fcntl(fd, F_SETFD, FD_CLOEXEC);
}

int accept_nonblocking(int lfd, struct sockaddr_storage *ss, socklen_t *len) {
#ifdef __linux__
    return accept4(lfd, (struct sockaddr *)ss, len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int fd = accept(lfd, (struct sockaddr *)ss, len);
    if (fd >= 0 && set_nonblocking(fd) != 0) {
        close(fd);
        return -1;
    }
    return fd;
#endif
}

static int make_socket(const frontend_cfg_t *f, char *err, size_t errlen) {
    int fd = socket(f->addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, errlen, "%s: socket: %s", f->listen, strerror(errno));
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) != 0) {
        snprintf(err, errlen, "%s: SO_REUSEPORT: %s", f->listen, strerror(errno));
        close(fd);
        return -1;
    }
#endif
    if (bind(fd, (const struct sockaddr *)&f->addr, f->addrlen) != 0) {
        snprintf(err, errlen, "%s: no se puede usar el puerto: %s", f->listen, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

int listener_check(const frontend_cfg_t *f, char *err, size_t errlen) {
    int fd = make_socket(f, err, errlen);
    if (fd < 0) return -1;
    close(fd);
    return 0;
}

int listener_open(const frontend_cfg_t *f, char *err, size_t errlen) {
    int fd = make_socket(f, err, errlen);
    if (fd < 0) return -1;
    if (set_nonblocking(fd) != 0 || listen(fd, SOMAXCONN) != 0) {
        snprintf(err, errlen, "%s: listen: %s", f->listen, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}
