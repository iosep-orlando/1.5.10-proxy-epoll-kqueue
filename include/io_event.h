/*
 * io_event: una API de eventos de I/O, dos implementaciones.
 *
 *   io_event_epoll.c   Linux   (epoll, EPOLLET)
 *   io_event_kqueue.c  macOS / BSD (kqueue, EV_CLEAR)
 *
 * Todo se registra en modo edge-triggered: el kernel avisa UNA vez por
 * cambio de estado. Quien recibe IO_READ tiene que leer hasta EAGAIN, y quien
 * recibe IO_WRITE, escribir hasta EAGAIN (o hasta no tener más que escribir).
 */
#ifndef IO_EVENT_H
#define IO_EVENT_H

#include <stdint.h>

enum {
    IO_READ = 1u << 0,  /* hay datos para leer (o una conexión para aceptar) */
    IO_WRITE = 1u << 1, /* se puede escribir sin bloquear */
    IO_ERROR = 1u << 2, /* error en el socket */
    IO_HUP = 1u << 3,   /* el otro extremo cerró */
};

typedef struct io_loop io_loop_t;

/* Se llama una vez por evento. `events` es una combinación de IO_*.
 * `udata` es lo que se pasó al registrar el fd: tiene que permitir encontrarlo. */
typedef void (*io_handler_fn)(io_loop_t *loop, uint32_t events, void *udata);

/* Se llama después de cada tanda de eventos (y también si el poll venció sin eventos). */
typedef void (*io_batch_fn)(io_loop_t *loop, void *arg);

io_loop_t *io_loop_create(int max_events);
void io_loop_destroy(io_loop_t *loop);

/* `interest` es IO_READ, IO_WRITE o ambos. udata vuelve en cada evento del fd. */
int io_loop_add(io_loop_t *loop, int fd, uint32_t interest, void *udata);
int io_loop_mod(io_loop_t *loop, int fd, uint32_t interest, void *udata);
int io_loop_del(io_loop_t *loop, int fd);

/* Espera una tanda de eventos (como mucho timeout_ms; -1 = sin límite).
 * Devuelve cuántos eventos atendió, 0 si venció el tiempo, -1 si hubo error. */
int io_loop_poll(io_loop_t *loop, int timeout_ms, io_handler_fn handler);

/* Repite io_loop_poll hasta io_loop_stop(). Llama after_batch tras cada tanda. */
int io_loop_run(io_loop_t *loop, int timeout_ms, io_handler_fn handler, io_batch_fn after_batch, void *arg);
void io_loop_stop(io_loop_t *loop);

/* "epoll" o "kqueue": qué implementación se compiló. */
const char *io_backend_name(void);

#endif
