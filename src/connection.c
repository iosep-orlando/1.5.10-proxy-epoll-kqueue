/*
 * connection: la máquina de estados de una conexión cliente ↔ backend.
 *
 *   CS_READING     llegó el cliente; se espera la cabecera de la primera petición
 *   CS_CONNECTING  hay backend elegido y un connect() no bloqueante en curso
 *   CS_PROXYING    bytes en los dos sentidos; cada cabecera nueva del cliente se reescribe
 *   CS_DEAD        cerrada en esta tanda de eventos; se recicla al terminar la tanda
 *
 * Regla de edge-triggered: un evento solo enciende las banderas c_rd/c_wr/u_rd/u_wr.
 * pump() trabaja mientras pueda avanzar y apaga cada bandera recién cuando el
 * kernel responde EAGAIN. Si un buffer se llena, la bandera queda encendida y
 * el trabajo sigue en cuanto el otro lado libera espacio, sin esperar otro aviso.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "http_parser.h"
#include "listener.h"
#include "log.h"
#include "worker_internal.h"

/* Margen para los headers que agrega la reescritura. */
#define REWRITE_SLACK 256

static void touch(worker_t *w, conn_t *c) {
    /* Apagándose, una conexión quieta tiene DRAIN_IDLE_MS y no el idle normal:
     * así un keep-alive sin peticiones no retiene al worker hasta DRAIN_MAX_MS. */
    c->deadline = w->now + (w->draining ? DRAIN_IDLE_MS : w->cfg->idle_timeout_ms);
}

void conn_start_drain(worker_t *w) {
    for (conn_t *c = w->active; c; c = c->next)
        if (c->state != CS_CONNECTING && !c->lingering && c->deadline > w->now + DRAIN_IDLE_MS)
            c->deadline = w->now + DRAIN_IDLE_MS;
}

static backend_shared_t *bshared(worker_t *w, backend_t *b) {
    return &shared_backends(w->shm, w->generation)[b->id];
}

/* ---- Respuestas propias del proxy ------------------------------------------------ */

static void drop_upstream(worker_t *w, conn_t *c);

static void respond(worker_t *w, conn_t *c, int code) {
    const char *reason, *body;
    if (c->state == CS_PROXYING) {
        /* Puede haber una respuesta del backend a medio entregar: escribir la nuestra
         * la corrompería. Se termina de entregar lo que hay y se cierra. */
        c->close_after_flush = 1;
        return;
    }
    if (c->state == CS_CONNECTING) { /* abandonar el connect en curso */
        drop_upstream(w, c);
        c->state = CS_READING;
    }
    switch (code) {
    case 400:
        reason = "Bad Request", body = "Peticion HTTP invalida.\n";
        atomic_fetch_add(&w->stats->resp_400, 1);
        break;
    case 431:
        reason = "Request Header Fields Too Large", body = "La cabecera de la peticion es demasiado grande.\n";
        atomic_fetch_add(&w->stats->resp_431, 1);
        break;
    case 503:
        reason = "Service Unavailable", body = "El proxy esta al limite de conexiones. Proba de nuevo.\n";
        atomic_fetch_add(&w->stats->resp_503, 1);
        break;
    case 504:
        reason = "Gateway Timeout", body = "El servidor de destino no respondio a tiempo.\n";
        atomic_fetch_add(&w->stats->resp_504, 1);
        break;
    case 502:
    default:
        code = 502;
        reason = "Bad Gateway", body = "No hay un servidor disponible para este dominio.\n";
        atomic_fetch_add(&w->stats->resp_502, 1);
        break;
    }
    int n = snprintf(c->u2c, w->slot,
                     "HTTP/1.1 %d %s\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     code, reason, strlen(body), body);
    c->u2c_off = 0;
    c->u2c_len = n > 0 ? (size_t)n : 0;
    c->close_after_flush = 1;
    c->c_wr = 1; /* se intenta escribir ya; si no se puede, llegará IO_WRITE */
    c->deadline = w->now + w->cfg->idle_timeout_ms;
}

/* ---- Ciclo de vida ------------------------------------------------------------------ */

static void list_remove(worker_t *w, conn_t *c) {
    if (c->prev) c->prev->next = c->next;
    else w->active = c->next;
    if (c->next) c->next->prev = c->prev;
    c->prev = c->next = NULL;
}

static void drop_upstream(worker_t *w, conn_t *c) {
    if (c->up.h.fd >= 0) {
        io_loop_del(w->loop, c->up.h.fd);
        close(c->up.h.fd);
        c->up.h.fd = -1;
    }
    if (c->backend) {
        c->backend->active_conns--;
        atomic_fetch_sub(&bshared(w, c->backend)->active, 1);
        c->backend = NULL;
    }
    c->u_rd = c->u_wr = 0;
}

void conn_close(worker_t *w, conn_t *c) {
    if (c->state == CS_DEAD || c->state == CS_FREE) return;
    drop_upstream(w, c);
    io_loop_del(w->loop, c->cli.h.fd);
    close(c->cli.h.fd);
    c->cli.h.fd = -1;
    bpool_release(w->bufs, c->rbuf);
    bpool_release(w->bufs, c->c2u);
    bpool_release(w->bufs, c->u2c);
    c->rbuf = c->c2u = c->u2c = NULL;
    router_release(c->router);
    c->router = NULL;
    list_remove(w, c);
    w->nactive--;
    atomic_fetch_sub(&w->stats->active, 1);
    /* No se recicla todavía: otro evento de esta misma tanda puede apuntar a esta conexión. */
    c->state = CS_DEAD;
    c->next_free = w->dead;
    w->dead = c;
}

void conn_recycle_dead(worker_t *w) {
    while (w->dead) {
        conn_t *c = w->dead;
        w->dead = c->next_free;
        c->state = CS_FREE;
        c->next_free = w->free_list;
        w->free_list = c;
    }
}

/* ---- Backend ------------------------------------------------------------------------ */

static int max_attempts(const conn_t *c) {
    int n = c->pool ? c->pool->count : 1;
    return n < 3 ? n : 3;
}

/* Elige un backend y arranca el connect(). Si no hay ninguno, responde 502. */
static void start_upstream(worker_t *w, conn_t *c) {
    while (c->attempts < max_attempts(c)) {
        c->attempts++;
        backend_t *b = bp_pick(c->pool, w->now);
        if (!b) break;
        int fd = socket(b->addr.ss_family, SOCK_STREAM, 0);
        if (fd < 0 || set_nonblocking(fd) != 0) {
            if (fd >= 0) close(fd);
            LOGE("socket: %s", strerror(errno));
            break;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (connect(fd, (const struct sockaddr *)&b->addr, b->addrlen) != 0 && errno != EINPROGRESS) {
            /* Rechazo inmediato (típico en localhost): cuenta como fallo y se prueba otro. */
            close(fd);
            bp_report_failure(c->pool, b, w->now);
            atomic_fetch_add(&bshared(w, b)->failures, 1);
            continue;
        }
        c->up.h.fd = fd;
        c->backend = b;
        b->active_conns++;
        b->requests++;
        backend_shared_t *s = bshared(w, b);
        atomic_fetch_add(&s->active, 1);
        atomic_fetch_add(&s->requests, 1);
        if (io_loop_add(w->loop, fd, IO_READ | IO_WRITE, &c->up) != 0) {
            drop_upstream(w, c);
            break;
        }
        c->state = CS_CONNECTING;
        c->deadline = w->now + w->cfg->connect_timeout_ms;
        return;
    }
    respond(w, c, 502);
}

/* El connect() terminó (bien o mal). */
static void finish_connect(worker_t *w, conn_t *c, int timed_out) {
    int soerr = timed_out ? ETIMEDOUT : 0;
    socklen_t len = sizeof soerr;
    if (!timed_out && getsockopt(c->up.h.fd, SOL_SOCKET, SO_ERROR, &soerr, &len) != 0) soerr = errno;
    if (soerr == 0) {
        /* SO_ERROR en 0 también puede significar "todavía conectando" (p. ej. un evento
         * viejo del socket anterior en la misma tanda de kqueue). getpeername lo confirma. */
        struct sockaddr_storage peer;
        socklen_t plen = sizeof peer;
        if (getpeername(c->up.h.fd, (struct sockaddr *)&peer, &plen) != 0) {
            if (errno == ENOTCONN) return; /* sigue en curso: esperar el próximo evento */
            soerr = errno;
        }
    }
    if (soerr == 0) {
        bp_report_success(c->backend);
        c->state = CS_PROXYING;
        c->u_wr = 1;
        touch(w, c);
        return;
    }
    LOGD("conexión a %s falló: %s", c->backend->address, strerror(soerr));
    backend_t *b = c->backend;
    bp_report_failure(c->pool, b, w->now);
    atomic_fetch_add(&bshared(w, b)->failures, 1);
    drop_upstream(w, c);
    if (c->attempts < max_attempts(c)) {
        start_upstream(w, c); /* nada se envió todavía: se prueba con otro backend */
    } else {
        respond(w, c, timed_out ? 504 : 502);
    }
}

/* ---- Del cliente al backend ------------------------------------------------------------ */

static void consume_rbuf(conn_t *c, size_t n) {
    memmove(c->rbuf, c->rbuf + n, c->rlen - n);
    c->rlen -= n;
}

static size_t c2u_room(worker_t *w, conn_t *c) {
    if (c->c2u_off > 0) { /* compactar: lo ya enviado se descarta */
        memmove(c->c2u, c->c2u + c->c2u_off, c->c2u_len - c->c2u_off);
        c->c2u_len -= c->c2u_off;
        c->c2u_off = 0;
    }
    return w->slot - c->c2u_len;
}

/* Devuelve 1 si avanzó, 0 si no, -1 si la conexión cambió de estado y hay que cortar. */
static int process_input(worker_t *w, conn_t *c) {
    int progress = 0;
    while (c->rlen > 0 && !c->close_after_flush) {
        if (c->mode != M_HEAD) {
            size_t n = c->rlen, room = c2u_room(w, c);
            if (n > room) n = room;
            if (c->mode == M_BODY && (int64_t)n > c->body_left) n = (size_t)c->body_left;
            if (n == 0) break;
            memcpy(c->c2u + c->c2u_len, c->rbuf, n);
            c->c2u_len += n;
            consume_rbuf(c, n);
            if (c->mode == M_BODY && (c->body_left -= (int64_t)n) == 0) c->mode = M_HEAD;
            progress = 1;
            continue;
        }

        /* M_HEAD: la cabecera se reescribe en un c2u vacío (lo anterior ya se envió). */
        if (c->c2u_len > c->c2u_off) break;
        http_request_t req;
        http_status_t st = http_parse_request(c->rbuf, c->rlen, w->slot - REWRITE_SLACK, &req);
        if (st == HTTP_INCOMPLETE) break;
        if (st != HTTP_OK) {
            respond(w, c, st == HTTP_TOO_LARGE ? 431 : 400);
            return -1;
        }

        backend_pool_t *pool = router_lookup(c->router, req.host, req.host_len);
        if (c->state == CS_READING) {
            c->pool = pool;
            if (!pool) {
                respond(w, c, 502);
                return -1;
            }
        } else if (pool != c->pool) {
            /* Otro dominio por la misma conexión: se termina la respuesta en curso y se cierra;
             * el cliente abre una conexión nueva, que se enruta desde cero. */
            c->close_after_flush = 1;
            break;
        }

        http_forward_t fwd = {.client_ip = c->ip, .proto = c->proto};
        c2u_room(w, c);
        ssize_t n = http_rewrite_head(c->rbuf, req.head_len, &fwd, c->c2u, w->slot);
        if (n < 0) {
            respond(w, c, 431);
            return -1;
        }
        c->c2u_len = (size_t)n;
        consume_rbuf(c, req.head_len);
        c->mode = req.chunked ? M_TUNNEL : req.content_length > 0 ? M_BODY : M_HEAD;
        c->body_left = req.content_length > 0 ? req.content_length : 0;
        atomic_fetch_add(&w->stats->requests, 1);
        if (w->cfg->access_log) LOGI("acceso %s host=%s pool=%s", c->ip, req.host_len ? req.host : "-", pool->name);
        progress = 1;
        if (c->state == CS_READING) {
            start_upstream(w, c);
            if (c->state != CS_CONNECTING) return -1; /* respondió 502 */
        }
    }
    return progress;
}

/* ---- El bombeo ------------------------------------------------------------------------- */

#define LINGER_MS 2000

/* Cierre diferido. Si se cierra un socket con datos del cliente sin leer, el
 * kernel manda RST y el cliente puede perder la respuesta que ya le enviamos
 * (típico con un 431: la cabecera enorme sigue llegando). Por eso: shutdown
 * de escritura, descartar lo que llegue hasta que el cliente cierre (o 2 s),
 * y recién ahí cerrar. Es lo que nginx llama lingering_close. */
static void start_linger(worker_t *w, conn_t *c) {
    drop_upstream(w, c);
    if (c->c_eof) {
        conn_close(w, c);
        return;
    }
    shutdown(c->cli.h.fd, SHUT_WR);
    c->lingering = 1;
    c->c_rd = 1;
    c->deadline = w->now + LINGER_MS;
}

static void linger_drain(worker_t *w, conn_t *c) {
    char sink[4096];
    for (;;) {
        ssize_t n = read(c->cli.h.fd, sink, sizeof sink);
        if (n > 0) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n < 0 && errno == EINTR) continue;
        conn_close(w, c); /* EOF o error: ya se puede cerrar sin RST */
        return;
    }
}

static void pump(worker_t *w, conn_t *c) {
    int progress;
    if (c->lingering) {
        linger_drain(w, c);
        return;
    }
    do {
        progress = 0;

        /* 1. Leer del cliente */
        if (c->c_rd && !c->c_eof && !c->close_after_flush && c->rlen < w->slot) {
            ssize_t n = read(c->cli.h.fd, c->rbuf + c->rlen, w->slot - c->rlen);
            if (n > 0) {
                c->rlen += (size_t)n;
                progress = 1;
                touch(w, c);
            } else if (n == 0) {
                c->c_eof = 1;
                progress = 1;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                c->c_rd = 0;
            } else if (errno != EINTR) {
                conn_close(w, c);
                return;
            }
        }

        /* 2. Analizar y mover hacia c2u */
        if (c->rlen > 0) {
            int r = process_input(w, c);
            if (c->state == CS_DEAD) return;
            if (r != 0) progress = 1;
        }

        /* 3. Escribir al backend */
        if (c->state == CS_PROXYING && c->u_wr && c->c2u_len > c->c2u_off) {
            ssize_t n = write(c->up.h.fd, c->c2u + c->c2u_off, c->c2u_len - c->c2u_off);
            if (n > 0) {
                c->c2u_off += (size_t)n;
                c->forwarded = 1;
                touch(w, c);
                atomic_fetch_add(&w->stats->bytes_in, (uint64_t)n);
                if (c->c2u_off == c->c2u_len) c->c2u_off = c->c2u_len = 0;
                progress = 1;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                c->u_wr = 0;
            } else if (n < 0 && errno != EINTR) {
                c->u_eof = 1; /* el backend se fue: lo que haya en u2c se entrega y se cierra */
            }
        }

        /* El cliente terminó de mandar y ya no queda nada para el backend: medio cierre. */
        if (c->c_eof && c->state == CS_PROXYING && !c->up_shut && c->rlen == 0 && c->c2u_len == c->c2u_off) {
            shutdown(c->up.h.fd, SHUT_WR);
            c->up_shut = 1;
        }

        /* 4. Leer del backend */
        if (c->state == CS_PROXYING && c->u_rd && !c->u_eof && c->u2c_len < w->slot) {
            if (c->u2c_off == c->u2c_len) c->u2c_off = c->u2c_len = 0;
            ssize_t n = read(c->up.h.fd, c->u2c + c->u2c_len, w->slot - c->u2c_len);
            if (n > 0) {
                c->u2c_len += (size_t)n;
                progress = 1;
                touch(w, c);
            } else if (n == 0) {
                c->u_eof = 1;
                progress = 1;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                c->u_rd = 0;
            } else if (errno != EINTR) {
                c->u_eof = 1;
                progress = 1;
            }
        }

        /* 5. Escribir al cliente */
        if (c->c_wr && c->u2c_len > c->u2c_off) {
            ssize_t n = write(c->cli.h.fd, c->u2c + c->u2c_off, c->u2c_len - c->u2c_off);
            if (n > 0) {
                c->u2c_off += (size_t)n;
                touch(w, c); /* un cliente lento que sigue recibiendo no está inactivo */
                atomic_fetch_add(&w->stats->bytes_out, (uint64_t)n);
                if (c->u2c_off == c->u2c_len) c->u2c_off = c->u2c_len = 0;
                progress = 1;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                c->c_wr = 0;
            } else if (n < 0 && errno != EINTR) {
                conn_close(w, c);
                return;
            }
        }
    } while (progress);

    int flushed = c->u2c_len == c->u2c_off;
    if (flushed && (c->close_after_flush || c->u_eof)) {
        start_linger(w, c); /* respuesta entregada (propia, o el backend cerró y ya entregamos todo) */
        if (c->lingering) linger_drain(w, c);
    } else if (c->c_eof && c->state == CS_READING) {
        conn_close(w, c); /* se fue antes de mandar una petición completa */
    }
}

/* ---- Entradas desde el worker ----------------------------------------------------------- */

void conn_on_event(worker_t *w, conn_ep_t *ep, uint32_t events) {
    conn_t *c = ep->c;
    if (c->state == CS_DEAD || c->state == CS_FREE) return;
    if (ep->h.kind == EP_CLIENT) {
        if (events & (IO_READ | IO_HUP | IO_ERROR)) c->c_rd = 1;
        if (events & IO_WRITE) c->c_wr = 1;
    } else {
        if (c->state == CS_CONNECTING) {
            if (events & (IO_WRITE | IO_ERROR | IO_HUP)) finish_connect(w, c, 0);
            if (c->state != CS_PROXYING) { /* reintentando con otro backend, o respondió error */
                pump(w, c);
                return;
            }
        }
        if (events & (IO_READ | IO_HUP | IO_ERROR)) c->u_rd = 1;
        if (events & IO_WRITE) c->u_wr = 1;
    }
    pump(w, c);
}

static void reject(worker_t *w, int fd) {
    static const char msg[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    ssize_t ignored = write(fd, msg, sizeof msg - 1); /* mejor esfuerzo: el socket recién aceptado tiene lugar */
    (void)ignored;
    close(fd);
    atomic_fetch_add(&w->stats->resp_503, 1);
}

void conn_accept_all(worker_t *w, listener_ep_t *l) {
    l->pending = 0;
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int fd = accept_nonblocking(l->h.fd, &ss, &sl);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
                /* Sin descriptores: las conexiones esperan en el backlog y se reintenta en el próximo barrido. */
                l->pending = 1;
                LOGW("accept: %s; se reintenta", strerror(errno));
            }
            return; /* EAGAIN: no hay más */
        }
        if (w->draining) {
            close(fd);
            continue;
        }
        conn_t *c = w->free_list;
        char *rb = c ? bpool_acquire(w->bufs) : NULL;
        char *cu = rb ? bpool_acquire(w->bufs) : NULL;
        char *uc = cu ? bpool_acquire(w->bufs) : NULL;
        if (!uc) {
            bpool_release(w->bufs, rb);
            bpool_release(w->bufs, cu);
            reject(w, fd);
            continue;
        }
        w->free_list = c->next_free;
        memset(c, 0, sizeof *c);
        c->cli = (conn_ep_t){.h = {.kind = EP_CLIENT, .fd = fd}, .c = c};
        c->up = (conn_ep_t){.h = {.kind = EP_UPSTREAM, .fd = -1}, .c = c};
        c->rbuf = rb;
        c->c2u = cu;
        c->u2c = uc;
        c->state = CS_READING;
        c->mode = M_HEAD;
        snprintf(c->proto, sizeof c->proto, "%s", l->proto);
        if (ss.ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, c->ip, sizeof c->ip);
        else if (ss.ss_family == AF_INET6)
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, c->ip, sizeof c->ip);
        else snprintf(c->ip, sizeof c->ip, "unix");
        c->router = w->cfg->router;
        router_retain(c->router);
        touch(w, c);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

        c->next = w->active;
        if (w->active) w->active->prev = c;
        w->active = c;
        w->nactive++;
        atomic_fetch_add(&w->stats->accepted, 1);
        atomic_fetch_add(&w->stats->active, 1);
        if (io_loop_add(w->loop, fd, IO_READ | IO_WRITE, &c->cli) != 0) conn_close(w, c);
    }
}

void conn_sweep(worker_t *w) {
    conn_t *c = w->active;
    while (c) {
        conn_t *next = c->next;
        if (c->deadline <= w->now) {
            if (c->lingering) {
                conn_close(w, c);
            } else if (c->state == CS_CONNECTING) {
                finish_connect(w, c, 1);
                pump(w, c);
            } else {
                atomic_fetch_add(&w->stats->timeouts, 1);
                conn_close(w, c);
            }
        }
        c = next;
    }
}
