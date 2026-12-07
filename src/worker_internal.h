/* Estructuras internas que comparten worker.c y connection.c. */
#ifndef WORKER_INTERNAL_H
#define WORKER_INTERNAL_H

#define DRAIN_IDLE_MS 1000 /* apagándose: plazo para una conexión sin tráfico */

#include <stdint.h>
#include <sys/socket.h>

#include "buffer_pool.h"
#include "config.h"
#include "io_event.h"
#include "shared.h"

/* Todo lo que se registra en el event loop empieza con esta cabecera:
 * con `kind` el handler sabe qué recibió. */
typedef enum { EP_LISTENER = 1, EP_CLIENT, EP_UPSTREAM, EP_SIGNAL } ep_kind_t;

typedef struct {
    ep_kind_t kind;
    int fd;
} ep_head_t;

typedef struct {
    ep_head_t h;
    char proto[8];   /* X-Forwarded-Proto de este frontend */
    int pending;     /* quedaron conexiones sin aceptar (EMFILE): reintentar */
} listener_ep_t;

typedef struct conn conn_t;

typedef struct {
    ep_head_t h;
    conn_t *c;
} conn_ep_t;

typedef enum { CS_FREE = 0, CS_READING, CS_CONNECTING, CS_PROXYING, CS_DEAD } conn_state_t;

/* Qué viene del cliente a continuación. */
typedef enum {
    M_HEAD,   /* una cabecera nueva: se analiza y se reescribe */
    M_BODY,   /* body_left bytes de cuerpo: pasan tal cual */
    M_TUNNEL, /* cuerpo chunked: ya no se analiza, todo pasa tal cual */
} req_mode_t;

struct conn {
    conn_ep_t cli, up;
    conn_state_t state;
    req_mode_t mode;
    int64_t body_left;
    char ip[46];
    char proto[8];

    char *rbuf;  /* recibido del cliente y todavía sin procesar */
    size_t rlen;
    char *c2u;   /* listo para enviar al backend */
    size_t c2u_len, c2u_off;
    char *u2c;   /* recibido del backend, para enviar al cliente */
    size_t u2c_len, u2c_off;

    /* Edge-triggered: el kernel avisa una vez; recordamos si cada lado sigue listo. */
    unsigned c_rd : 1, c_wr : 1, u_rd : 1, u_wr : 1;
    unsigned c_eof : 1, u_eof : 1, up_shut : 1;
    unsigned close_after_flush : 1; /* cerrar cuando se haya entregado u2c */
    unsigned forwarded : 1;         /* ya se mandaron bytes al backend: no se reintenta otro */
    unsigned lingering : 1;         /* cierre diferido: se descarta lo que siga mandando el cliente */

    router_t *router;               /* el de la config vigente al aceptar (con referencia) */
    backend_pool_t *pool;
    backend_t *backend;
    int attempts;
    int64_t deadline;

    conn_t *prev, *next;            /* lista de conexiones vivas */
    conn_t *next_free;
};

typedef struct worker {
    int id;
    const char *config_path;
    io_loop_t *loop;
    proxy_config_t *cfg;
    shared_t *shm;
    worker_stats_t *stats;
    uint64_t generation;

    listener_ep_t *listeners;
    int nlisteners;

    conn_t *conns;      /* arena de max_connections */
    int max_conns;
    conn_t *free_list;
    conn_t *active;
    int nactive;
    conn_t *dead;       /* cerradas en esta tanda: se reciclan al terminarla */
    buffer_pool_t *bufs;
    size_t slot;

    ep_head_t sig;      /* lado de lectura del self-pipe de señales */
    int64_t now;
    int64_t last_sweep;
    int draining;
    int64_t drain_deadline;
} worker_t;

/* connection.c */
void conn_accept_all(worker_t *w, listener_ep_t *l);
void conn_on_event(worker_t *w, conn_ep_t *ep, uint32_t events);
void conn_sweep(worker_t *w);
void conn_start_drain(worker_t *w);
void conn_close(worker_t *w, conn_t *c);
void conn_recycle_dead(worker_t *w);

#endif
