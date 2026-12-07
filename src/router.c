#include "router.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *host;            /* NULL = celda vacía */
    size_t len;
    backend_pool_t *pool;
} exact_t;

typedef struct {
    char *suffix;          /* ".ejemplo.com" (con el punto) */
    size_t len;
    backend_pool_t *pool;
} wildcard_t;

struct router {
    _Atomic int refcount;
    exact_t *table;        /* tamaño potencia de 2, ocupación <= 50 % */
    size_t cap, used;
    wildcard_t *wild;
    int nwild;
    backend_pool_t *fallback;
    backend_pool_t **pools;
    int npools;
    int routes;
};

unsigned long router_djb2(const char *s, size_t len) {
    unsigned long h = 5381;
    for (size_t i = 0; i < len; i++) h = ((h << 5) + h) + (unsigned char)s[i];
    return h;
}

router_t *router_create(void) {
    router_t *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->cap = 16;
    r->table = calloc(r->cap, sizeof *r->table);
    if (!r->table) {
        free(r);
        return NULL;
    }
    atomic_store(&r->refcount, 1);
    return r;
}

static exact_t *slot_for(exact_t *table, size_t cap, const char *host, size_t len) {
    size_t i = router_djb2(host, len) & (cap - 1);
    while (table[i].host && !(table[i].len == len && memcmp(table[i].host, host, len) == 0)) i = (i + 1) & (cap - 1);
    return &table[i];
}

static int grow(router_t *r) {
    size_t ncap = r->cap * 2;
    exact_t *nt = calloc(ncap, sizeof *nt);
    if (!nt) return -1;
    for (size_t i = 0; i < r->cap; i++)
        if (r->table[i].host) *slot_for(nt, ncap, r->table[i].host, r->table[i].len) = r->table[i];
    free(r->table);
    r->table = nt;
    r->cap = ncap;
    return 0;
}

void router_own_pool(router_t *r, backend_pool_t *pool) {
    for (int i = 0; i < r->npools; i++)
        if (r->pools[i] == pool) return;
    backend_pool_t **np = realloc(r->pools, (size_t)(r->npools + 1) * sizeof *np);
    if (!np) return;
    r->pools = np;
    r->pools[r->npools++] = pool;
}

static int cmp_wild(const void *a, const void *b) {
    const wildcard_t *x = a, *y = b;
    return (x->len < y->len) - (x->len > y->len); /* más largo primero */
}

int router_add(router_t *r, const char *pattern, backend_pool_t *pool, char *err, size_t errlen) {
    size_t len = strlen(pattern);
    router_own_pool(r, pool);
    if (strcmp(pattern, "default") == 0) {
        if (r->fallback) {
            snprintf(err, errlen, "la ruta «default» está repetida");
            return -1;
        }
        r->fallback = pool;
    } else if (len > 2 && pattern[0] == '*' && pattern[1] == '.') {
        for (int i = 0; i < r->nwild; i++)
            if (strcmp(r->wild[i].suffix, pattern + 1) == 0) {
                snprintf(err, errlen, "la ruta «%s» está repetida", pattern);
                return -1;
            }
        wildcard_t *nw = realloc(r->wild, (size_t)(r->nwild + 1) * sizeof *nw);
        if (!nw) return -1;
        r->wild = nw;
        r->wild[r->nwild].suffix = strdup(pattern + 1);
        r->wild[r->nwild].len = len - 1;
        r->wild[r->nwild].pool = pool;
        r->nwild++;
        qsort(r->wild, (size_t)r->nwild, sizeof *r->wild, cmp_wild);
    } else {
        if (len == 0 || strchr(pattern, '*')) {
            snprintf(err, errlen, "ruta «%s» inválida: use un dominio, *.dominio o default", pattern);
            return -1;
        }
        if ((r->used + 1) * 2 > r->cap && grow(r) != 0) return -1;
        exact_t *s = slot_for(r->table, r->cap, pattern, len);
        if (s->host) {
            snprintf(err, errlen, "la ruta «%s» está repetida", pattern);
            return -1;
        }
        s->host = strdup(pattern);
        s->len = len;
        s->pool = pool;
        r->used++;
    }
    r->routes++;
    return 0;
}

backend_pool_t *router_lookup(const router_t *r, const char *host, size_t len) {
    if (len > 0) {
        exact_t *s = slot_for(r->table, r->cap, host, len);
        if (s->host) return s->pool;
        for (int i = 0; i < r->nwild; i++) {
            const wildcard_t *w = &r->wild[i];
            /* "*.ejemplo.com" cubre "a.ejemplo.com" y "a.b.ejemplo.com", no "ejemplo.com". */
            if (len > w->len && memcmp(host + len - w->len, w->suffix, w->len) == 0) return w->pool;
        }
    }
    return r->fallback;
}

int router_pool_count(const router_t *r) {
    return r->npools;
}

backend_pool_t *router_pool_at(const router_t *r, int i) {
    return (i >= 0 && i < r->npools) ? r->pools[i] : NULL;
}

int router_route_count(const router_t *r) {
    return r->routes;
}

void router_retain(router_t *r) {
    atomic_fetch_add_explicit(&r->refcount, 1, memory_order_relaxed);
}

int router_refcount(router_t *r) {
    return atomic_load(&r->refcount);
}

void router_release(router_t *r) {
    if (!r || atomic_fetch_sub_explicit(&r->refcount, 1, memory_order_acq_rel) != 1) return;
    for (size_t i = 0; i < r->cap; i++) free(r->table[i].host);
    free(r->table);
    for (int i = 0; i < r->nwild; i++) free(r->wild[i].suffix);
    free(r->wild);
    for (int i = 0; i < r->npools; i++) bp_destroy(r->pools[i]);
    free(r->pools);
    free(r);
}
