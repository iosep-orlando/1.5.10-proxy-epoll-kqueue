/*
 * io_event sobre kqueue (macOS / BSD). EV_CLEAR es el equivalente de
 * EPOLLET: el filtro se "resetea" al entregarse y no se repite hasta un
 * nuevo cambio. Lectura y escritura son dos filtros distintos en kqueue,
 * así que un mismo fd puede llegar en dos eventos de la misma tanda.
 */
#include "io_event.h"
#include "io_event_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

struct io_loop {
    int kq;
    int max_events;
    volatile int running;
    struct kevent *events;
};

volatile int *io_loop_running_flag(io_loop_t *loop) {
    return &loop->running;
}

const char *io_backend_name(void) {
    return "kqueue";
}

io_loop_t *io_loop_create(int max_events) {
    if (max_events <= 0) max_events = 256;
    io_loop_t *loop = calloc(1, sizeof *loop);
    if (!loop) return NULL;
    loop->events = calloc((size_t)max_events, sizeof *loop->events);
    loop->kq = kqueue();
    if (!loop->events || loop->kq < 0) {
        free(loop->events);
        if (loop->kq >= 0) close(loop->kq);
        free(loop);
        return NULL;
    }
    loop->max_events = max_events;
    return loop;
}

void io_loop_destroy(io_loop_t *loop) {
    if (!loop) return;
    close(loop->kq);
    free(loop->events);
    free(loop);
}

/* Deja registrados exactamente los filtros pedidos: agrega los que se quieren
 * (EV_ADD sobre uno existente lo actualiza) y borra los que no.
 * No se usa EV_ADD|EV_DISABLE: macOS lo acepta, pero libkqueue (la emulación
 * de kqueue en Linux con la que se prueba esta implementación) responde EFAULT. */
static int apply(io_loop_t *loop, int fd, uint32_t interest, void *udata) {
    struct kevent add[2], del[2];
    int nadd = 0, ndel = 0;
    if (interest & IO_READ) EV_SET(&add[nadd++], (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, udata);
    else EV_SET(&del[ndel++], (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    if (interest & IO_WRITE) EV_SET(&add[nadd++], (uintptr_t)fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, udata);
    else EV_SET(&del[ndel++], (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    /* Un cambio por llamada: libkqueue devuelve EFAULT si se le pasan varios
     * sin lista de eventos de salida (macOS lo acepta; así funciona en ambos). */
    for (int i = 0; i < ndel; i++) kevent(loop->kq, &del[i], 1, NULL, 0, NULL); /* ENOENT si no estaba: da igual */
    for (int i = 0; i < nadd; i++)
        if (kevent(loop->kq, &add[i], 1, NULL, 0, NULL) < 0) return -1;
    return 0;
}

int io_loop_add(io_loop_t *loop, int fd, uint32_t interest, void *udata) {
    return apply(loop, fd, interest, udata);
}

int io_loop_mod(io_loop_t *loop, int fd, uint32_t interest, void *udata) {
    return apply(loop, fd, interest, udata);
}

int io_loop_del(io_loop_t *loop, int fd) {
    struct kevent ch;
    /* De a uno: si uno de los dos filtros no estaba, el otro igual se borra. */
    EV_SET(&ch, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    kevent(loop->kq, &ch, 1, NULL, 0, NULL);
    EV_SET(&ch, (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    kevent(loop->kq, &ch, 1, NULL, 0, NULL);
    return 0;
}

int io_loop_poll(io_loop_t *loop, int timeout_ms, io_handler_fn handler) {
    struct timespec ts, *tsp = NULL;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        tsp = &ts;
    }
    int n = kevent(loop->kq, NULL, 0, loop->events, loop->max_events, tsp);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        struct kevent *k = &loop->events[i];
        uint32_t out = 0;
        if (k->flags & EV_ERROR) {
            out |= IO_ERROR;
        } else if (k->filter == EVFILT_READ) {
            out |= IO_READ;
        } else if (k->filter == EVFILT_WRITE) {
            out |= IO_WRITE;
        }
        if (k->flags & EV_EOF) out |= IO_HUP;
        handler(loop, out, k->udata);
    }
    return n;
}
