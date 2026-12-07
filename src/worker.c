#include "worker.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "listener.h"
#include "log.h"
#include "worker_internal.h"

#define SWEEP_EVERY_MS 250
#define DRAIN_MAX_MS 10000

/* Self-pipe: los handlers de señales solo escriben un byte; el trabajo real
 * se hace en el event loop, donde se puede llamar a cualquier función. */
static int sig_wr = -1;

static void on_signal(int signo) {
    int saved = errno;
    char ch = signo == SIGHUP ? 'h' : 't';
    ssize_t ignored = write(sig_wr, &ch, 1);
    (void)ignored;
    errno = saved;
}

static void reload(worker_t *w) {
    char err[512];
    proxy_config_t *cfg = config_load_file(w->config_path, err, sizeof err);
    if (!cfg) {
        LOGE("worker %d: recarga descartada, sigue la configuración anterior: %s", w->id, err);
        return;
    }
    uint64_t gen = atomic_load(&w->shm->generation);
    shared_attach_config(w->shm, gen, cfg);
    proxy_config_t *old = w->cfg;
    /* Las conexiones nuevas usan el router nuevo. Las que están en curso tienen
     * su propia referencia al viejo, que se libera cuando termina la última. */
    w->cfg = cfg;
    w->generation = gen;
    atomic_store(&w->stats->config_generation, gen);
    config_free(old);
    LOGI("worker %d: configuración recargada (generación %llu, %d conexiones siguen con la anterior)", w->id,
         (unsigned long long)gen, w->nactive);
}

static void start_drain(worker_t *w) {
    if (w->draining) return;
    w->draining = 1;
    w->drain_deadline = w->now + DRAIN_MAX_MS;
    for (int i = 0; i < w->nlisteners; i++) {
        io_loop_del(w->loop, w->listeners[i].h.fd);
        close(w->listeners[i].h.fd);
        w->listeners[i].h.fd = -1;
    }
    conn_start_drain(w);
    LOGI("worker %d: apagándose, esperando %d conexiones", w->id, w->nactive);
}

static void handle_signals(worker_t *w) {
    char buf[32];
    ssize_t n;
    while ((n = read(w->sig.fd, buf, sizeof buf)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == 'h') reload(w);
            else start_drain(w);
        }
    }
}

static worker_t *current; /* un worker por proceso */

static void on_event(io_loop_t *loop, uint32_t events, void *udata) {
    worker_t *w = current;
    ep_head_t *h = udata;
    switch (h->kind) {
    case EP_LISTENER:
        conn_accept_all(w, (listener_ep_t *)h);
        break;
    case EP_SIGNAL:
        handle_signals(w);
        break;
    case EP_CLIENT:
    case EP_UPSTREAM:
        conn_on_event(w, (conn_ep_t *)h, events);
        break;
    }
}

static void after_batch(io_loop_t *loop, void *arg) {
    worker_t *w = arg;
    conn_recycle_dead(w);
    w->now = now_ms();
    if (w->now - w->last_sweep >= SWEEP_EVERY_MS) {
        w->last_sweep = w->now;
        conn_sweep(w);
        conn_recycle_dead(w);
        for (int i = 0; i < w->nlisteners; i++)
            if (w->listeners[i].pending && w->listeners[i].h.fd >= 0) conn_accept_all(w, &w->listeners[i]);
    }
    if (w->draining && (w->nactive == 0 || w->now >= w->drain_deadline)) io_loop_stop(loop);
}

int worker_run(int id, const char *config_path, proxy_config_t *cfg, shared_t *shm) {
    worker_t *w = calloc(1, sizeof *w);
    if (!w) return 1;
    current = w;
    w->id = id;
    w->config_path = config_path;
    w->cfg = cfg;
    w->shm = shm;
    w->stats = &shm->workers[id];
    w->generation = atomic_load(&shm->generation);
    atomic_store(&w->stats->pid, (int)getpid());
    atomic_store(&w->stats->config_generation, w->generation);
    shared_attach_config(shm, w->generation, cfg);

    w->max_conns = cfg->max_connections;
    w->slot = 16384;
    w->conns = calloc((size_t)w->max_conns, sizeof *w->conns);
    w->bufs = bpool_create((size_t)w->max_conns * 3, w->slot);
    w->loop = io_loop_create(1024);
    w->listeners = calloc((size_t)cfg->nfrontends, sizeof *w->listeners);
    if (!w->conns || !w->bufs || !w->loop || !w->listeners) {
        LOGE("worker %d: sin memoria para %d conexiones", id, w->max_conns);
        return 1;
    }
    for (int i = w->max_conns - 1; i >= 0; i--) {
        w->conns[i].next_free = w->free_list;
        w->free_list = &w->conns[i];
    }

    int pfd[2];
    if (pipe(pfd) != 0 || set_nonblocking(pfd[0]) != 0 || set_nonblocking(pfd[1]) != 0) return 1;
    sig_wr = pfd[1];
    w->sig = (ep_head_t){.kind = EP_SIGNAL, .fd = pfd[0]};
    io_loop_add(w->loop, pfd[0], IO_READ, &w->sig);
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    for (int i = 0; i < cfg->nfrontends; i++) {
        char err[256];
        int fd = listener_open(&cfg->frontends[i], err, sizeof err);
        if (fd < 0) {
            LOGE("worker %d: %s", id, err);
            return 1;
        }
        listener_ep_t *l = &w->listeners[w->nlisteners++];
        l->h = (ep_head_t){.kind = EP_LISTENER, .fd = fd};
        snprintf(l->proto, sizeof l->proto, "%s", cfg->frontends[i].proto);
        io_loop_add(w->loop, fd, IO_READ, l);
    }
    LOGI("worker %d listo (%s, hasta %d conexiones)", id, io_backend_name(), w->max_conns);

    w->now = w->last_sweep = now_ms();
    io_loop_run(w->loop, SWEEP_EVERY_MS, on_event, after_batch, w);

    /* Apagado: lo que quede abierto se cierra. */
    while (w->active) conn_close(w, w->active);
    conn_recycle_dead(w);
    LOGI("worker %d terminó", id);
    config_free(w->cfg);
    bpool_destroy(w->bufs);
    io_loop_destroy(w->loop);
    free(w->listeners);
    free(w->conns);
    free(w);
    return 0;
}
