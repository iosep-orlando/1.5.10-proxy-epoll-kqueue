#include "buffer_pool.h"

#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>

struct buffer_pool {
    char *arena;       /* slots * slot_size bytes, reservados con mmap */
    size_t slots;
    size_t slot_size;
    uint32_t *free;    /* pila de índices libres */
    size_t nfree;
};

buffer_pool_t *bpool_create(size_t slots, size_t slot_size) {
    if (slots == 0 || slot_size == 0 || slots > UINT32_MAX) return NULL;
    buffer_pool_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->arena = mmap(NULL, slots * slot_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    p->free = malloc(slots * sizeof *p->free);
    if (p->arena == MAP_FAILED || !p->free) {
        if (p->arena != MAP_FAILED) munmap(p->arena, slots * slot_size);
        free(p->free);
        free(p);
        return NULL;
    }
    p->slots = slots;
    p->slot_size = slot_size;
    /* Al revés, para que el primer acquire devuelva el slot 0. */
    for (size_t i = 0; i < slots; i++) p->free[i] = (uint32_t)(slots - 1 - i);
    p->nfree = slots;
    return p;
}

void bpool_destroy(buffer_pool_t *p) {
    if (!p) return;
    munmap(p->arena, p->slots * p->slot_size);
    free(p->free);
    free(p);
}

char *bpool_acquire(buffer_pool_t *p) {
    if (p->nfree == 0) return NULL;
    return p->arena + (size_t)p->free[--p->nfree] * p->slot_size;
}

void bpool_release(buffer_pool_t *p, char *buf) {
    if (!buf) return;
    size_t off = (size_t)(buf - p->arena);
    /* Un puntero que no es de esta arena, o que no apunta al inicio de un slot, es un bug: se ignora. */
    if (buf < p->arena || off >= p->slots * p->slot_size || off % p->slot_size != 0) return;
    p->free[p->nfree++] = (uint32_t)(off / p->slot_size);
}

size_t bpool_slot_size(const buffer_pool_t *p) {
    return p->slot_size;
}

size_t bpool_in_use(const buffer_pool_t *p) {
    return p->slots - p->nfree;
}

size_t bpool_capacity(const buffer_pool_t *p) {
    return p->slots;
}
