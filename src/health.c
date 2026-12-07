#include "health.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "log.h"

typedef struct {
    int64_t next_at;
    int ok_streak;
    int fail_streak;
} probe_state_t;

struct health {
    shared_t *shm;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    int running;
    router_t *router;       /* referencia propia; protegida por lock */
    uint64_t generation;
    probe_state_t state[SHM_MAX_BACKENDS];
};

/* Espera a que el fd quede listo para `events` como mucho `ms`. */
static int wait_fd(int fd, short events, int ms) {
    struct pollfd p = {.fd = fd, .events = events};
    int rc;
    do rc = poll(&p, 1, ms);
    while (rc < 0 && errno == EINTR);
    return rc > 0 && !(p.revents & (POLLERR | POLLNVAL)) ? 0 : -1;
}

int health_probe(const backend_t *b, const health_cfg_t *hc) {
    int fd = socket(b->addr.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int ok = 0;
    if (connect(fd, (const struct sockaddr *)&b->addr, b->addrlen) != 0 && errno != EINPROGRESS) goto out;
    if (wait_fd(fd, POLLOUT, hc->timeout_ms) != 0) goto out;
    int soerr = 0;
    socklen_t len = sizeof soerr;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len) != 0 || soerr != 0) goto out;
    if (hc->type == HC_TCP) {
        ok = 1;
        goto out;
    }
    char req[512];
    int n = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: proxy-health\r\n\r\n", hc->path,
                     b->address);
    if (n <= 0 || write(fd, req, (size_t)n) != n) goto out;
    char resp[32];
    size_t got = 0;
    while (got < 12) { /* "HTTP/1.1 200" */
        if (wait_fd(fd, POLLIN, hc->timeout_ms) != 0) goto out;
        ssize_t r = read(fd, resp + got, sizeof resp - 1 - got);
        if (r <= 0) goto out;
        got += (size_t)r;
    }
    resp[got] = '\0';
    ok = strncmp(resp, "HTTP/1.", 7) == 0 && (resp[9] == '2' || resp[9] == '3');
out:
    close(fd);
    return ok;
}

static void check_pool(health_t *h, backend_pool_t *pool, backend_shared_t *table, int64_t now) {
    const health_cfg_t *hc = &pool->health;
    if (hc->type == HC_NONE) return;
    for (int i = 0; i < pool->count; i++) {
        backend_t *b = &pool->backends[i];
        probe_state_t *st = &h->state[b->id];
        if (st->next_at > now) continue;
        st->next_at = now + hc->interval_ms;
        int ok = health_probe(b, hc);
        backend_shared_t *s = &table[b->id];
        int was_up = atomic_load(&s->up);
        if (ok) {
            atomic_fetch_add(&s->checks_ok, 1);
            st->fail_streak = 0;
            if (!was_up && ++st->ok_streak >= hc->rise) {
                atomic_store(&s->up, 1);
                LOGI("health: %s (%s) volvió: %d chequeos buenos seguidos", b->name, pool->name, st->ok_streak);
            }
        } else {
            atomic_fetch_add(&s->checks_failed, 1);
            st->ok_streak = 0;
            if (was_up && ++st->fail_streak >= hc->fall) {
                atomic_store(&s->up, 0);
                LOGW("health: %s (%s) caído: %d chequeos fallidos seguidos", b->name, pool->name, st->fail_streak);
            }
        }
    }
}

static void *health_main(void *arg) {
    health_t *h = arg;
    pthread_mutex_lock(&h->lock);
    while (h->running) {
        router_t *r = h->router;
        uint64_t gen = h->generation;
        if (r) router_retain(r);
        pthread_mutex_unlock(&h->lock);

        if (r) {
            backend_shared_t *table = shared_backends(h->shm, gen);
            int64_t now = now_ms();
            for (int i = 0; i < router_pool_count(r); i++) check_pool(h, router_pool_at(r, i), table, now);
            router_release(r);
        }

        pthread_mutex_lock(&h->lock);
        /* Revisa cada 100 ms qué backend toca sondear (cada uno tiene su intervalo). */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        if (h->running) pthread_cond_timedwait(&h->wake, &h->lock, &ts);
    }
    pthread_mutex_unlock(&h->lock);
    return NULL;
}

health_t *health_start(shared_t *shm) {
    health_t *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->shm = shm;
    h->running = 1;
    pthread_mutex_init(&h->lock, NULL);
    pthread_cond_init(&h->wake, NULL);
    if (pthread_create(&h->thread, NULL, health_main, h) != 0) {
        free(h);
        return NULL;
    }
    return h;
}

void health_set_config(health_t *h, proxy_config_t *cfg, uint64_t generation) {
    router_retain(cfg->router);
    pthread_mutex_lock(&h->lock);
    router_t *old = h->router;
    h->router = cfg->router;
    h->generation = generation;
    memset(h->state, 0, sizeof h->state); /* los ids pueden haber cambiado: se sondea todo ya */
    pthread_cond_signal(&h->wake);
    pthread_mutex_unlock(&h->lock);
    if (old) router_release(old);
}

void health_stop(health_t *h) {
    if (!h) return;
    pthread_mutex_lock(&h->lock);
    h->running = 0;
    pthread_cond_signal(&h->wake);
    pthread_mutex_unlock(&h->lock);
    pthread_join(h->thread, NULL);
    if (h->router) router_release(h->router);
    pthread_mutex_destroy(&h->lock);
    pthread_cond_destroy(&h->wake);
    free(h);
}
