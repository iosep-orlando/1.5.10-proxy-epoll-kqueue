/* io_event sobre epoll (Linux). Todo en modo edge-triggered (EPOLLET). */
#include "io_event.h"
#include "io_event_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <unistd.h>

struct io_loop {
    int epfd;
    int max_events;
    volatile int running;
    struct epoll_event *events;
};

volatile int *io_loop_running_flag(io_loop_t *loop) {
    return &loop->running;
}

const char *io_backend_name(void) {
    return "epoll";
}

io_loop_t *io_loop_create(int max_events) {
    if (max_events <= 0) max_events = 256;
    io_loop_t *loop = calloc(1, sizeof *loop);
    if (!loop) return NULL;
    loop->events = calloc((size_t)max_events, sizeof *loop->events);
    loop->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (!loop->events || loop->epfd < 0) {
        free(loop->events);
        if (loop->epfd >= 0) close(loop->epfd);
        free(loop);
        return NULL;
    }
    loop->max_events = max_events;
    return loop;
}

void io_loop_destroy(io_loop_t *loop) {
    if (!loop) return;
    close(loop->epfd);
    free(loop->events);
    free(loop);
}

static uint32_t to_epoll(uint32_t interest) {
    uint32_t ev = EPOLLET | EPOLLRDHUP;
    if (interest & IO_READ) ev |= EPOLLIN;
    if (interest & IO_WRITE) ev |= EPOLLOUT;
    return ev;
}

static int ctl(io_loop_t *loop, int op, int fd, uint32_t interest, void *udata) {
    struct epoll_event ev = {.events = to_epoll(interest), .data.ptr = udata};
    return epoll_ctl(loop->epfd, op, fd, &ev);
}

int io_loop_add(io_loop_t *loop, int fd, uint32_t interest, void *udata) {
    return ctl(loop, EPOLL_CTL_ADD, fd, interest, udata);
}

int io_loop_mod(io_loop_t *loop, int fd, uint32_t interest, void *udata) {
    return ctl(loop, EPOLL_CTL_MOD, fd, interest, udata);
}

int io_loop_del(io_loop_t *loop, int fd) {
    return epoll_ctl(loop->epfd, EPOLL_CTL_DEL, fd, NULL);
}

int io_loop_poll(io_loop_t *loop, int timeout_ms, io_handler_fn handler) {
    int n = epoll_wait(loop->epfd, loop->events, loop->max_events, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        uint32_t e = loop->events[i].events, out = 0;
        if (e & EPOLLIN) out |= IO_READ;
        if (e & EPOLLOUT) out |= IO_WRITE;
        if (e & EPOLLERR) out |= IO_ERROR;
        if (e & (EPOLLHUP | EPOLLRDHUP)) out |= IO_HUP;
        handler(loop, out, loop->events[i].data.ptr);
    }
    return n;
}
