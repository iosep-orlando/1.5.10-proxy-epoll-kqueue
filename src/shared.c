#include "shared.h"

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include "io_event.h"

int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

shared_t *shared_create(void) {
    shared_t *shm = mmap(NULL, sizeof *shm, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shm == MAP_FAILED) return NULL;
    memset(shm, 0, sizeof *shm);
    shm->started_at_ms = now_ms();
    snprintf(shm->io_backend, sizeof shm->io_backend, "%s", io_backend_name());
    return shm;
}

void shared_destroy(shared_t *shm) {
    if (shm) munmap(shm, sizeof *shm);
}

backend_shared_t *shared_backends(shared_t *shm, uint64_t generation) {
    return shm->backends[generation & 1];
}

typedef struct {
    backend_shared_t *table;
    int n;
} publish_ctx_t;

static void publish_one(backend_pool_t *pool, backend_t *b, void *arg) {
    publish_ctx_t *ctx = arg;
    backend_shared_t *s = &ctx->table[b->id];
    memset(s, 0, sizeof *s);
    snprintf(s->pool, sizeof s->pool, "%s", pool->name);
    snprintf(s->name, sizeof s->name, "%s", b->name);
    snprintf(s->address, sizeof s->address, "%s", b->address);
    s->health_checked = pool->health.type != HC_NONE;
    atomic_store(&s->up, 1); /* arriba hasta que el health check diga lo contrario */
    ctx->n++;
}

int shared_publish_config(shared_t *shm, uint64_t generation, proxy_config_t *cfg) {
    if (cfg->nbackends > SHM_MAX_BACKENDS) return -1;
    publish_ctx_t ctx = {.table = shared_backends(shm, generation)};
    config_for_each_backend(cfg, publish_one, &ctx);
    shm->nbackends[generation & 1] = ctx.n;
    return 0;
}

static void attach_one(backend_pool_t *pool, backend_t *b, void *arg) {
    backend_shared_t *table = arg;
    b->up = &table[b->id].up;
}

void shared_attach_config(shared_t *shm, uint64_t generation, proxy_config_t *cfg) {
    config_for_each_backend(cfg, attach_one, shared_backends(shm, generation));
}
