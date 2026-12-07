/*
 * buffer_pool: arena de buffers de tamaño fijo (16 KB por defecto).
 *
 * Una sola reserva con mmap al arrancar y una freelist: pedir y devolver un
 * buffer es O(1) y no llama a malloc en el camino caliente. No es thread-safe:
 * cada worker tiene la suya y la usa desde su único hilo de event loop.
 */
#ifndef BUFFER_POOL_H
#define BUFFER_POOL_H

#include <stddef.h>

typedef struct buffer_pool buffer_pool_t;

buffer_pool_t *bpool_create(size_t slots, size_t slot_size);
void bpool_destroy(buffer_pool_t *pool);

/* Devuelve un buffer de slot_size bytes, o NULL si no quedan. */
char *bpool_acquire(buffer_pool_t *pool);
void bpool_release(buffer_pool_t *pool, char *buf);

size_t bpool_slot_size(const buffer_pool_t *pool);
size_t bpool_in_use(const buffer_pool_t *pool);
size_t bpool_capacity(const buffer_pool_t *pool);

#endif
