/*
 * router: de un Host a un pool de backends.
 *
 * Orden de búsqueda: dominio exacto → comodín *.dominio (el más específico
 * gana) → ruta "default" → NULL (el proxy responde 502).
 *
 *   - Exactos: tabla hash con djb2 y direccionamiento abierto: O(1).
 *   - Comodines: lista ordenada del sufijo más largo al más corto.
 *
 * Recarga sin cortar (RCU con contador de referencias): cada conexión hace
 * router_retain() del router vigente al empezar y router_release() al
 * terminar. Al recargar se reemplaza el puntero al router vigente; el viejo
 * se libera solo cuando suelta la última conexión que lo usaba.
 */
#ifndef ROUTER_H
#define ROUTER_H

#include <stdatomic.h>
#include <stddef.h>

#include "backend_pool.h"

typedef struct router router_t;

router_t *router_create(void);

/* `pattern`: "api.ejemplo.com", "*.ejemplo.com" o "default". El router pasa a
 * ser dueño del pool (puede apuntarse desde varias rutas; se agrega con router_own_pool). */
int router_add(router_t *r, const char *pattern, backend_pool_t *pool, char *err, size_t errlen);
void router_own_pool(router_t *r, backend_pool_t *pool);

backend_pool_t *router_lookup(const router_t *r, const char *host, size_t host_len);

/* Pools en propiedad del router (para health checks y estadísticas). */
int router_pool_count(const router_t *r);
backend_pool_t *router_pool_at(const router_t *r, int i);
int router_route_count(const router_t *r);

void router_retain(router_t *r);
void router_release(router_t *r); /* libera router y pools al llegar a 0 */
int router_refcount(router_t *r);

/* djb2 de Dan Bernstein: hash = hash * 33 + c. */
unsigned long router_djb2(const char *s, size_t len);

#endif
