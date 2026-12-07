#include "backend_pool.h"

#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

backend_pool_t *bp_create(const char *name, balance_t balance) {
    backend_pool_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    snprintf(p->name, sizeof p->name, "%s", name);
    p->balance = balance;
    p->max_fails = 3;
    p->fail_timeout_ms = 10000;
    p->health.interval_ms = 2000;
    p->health.timeout_ms = 1000;
    p->health.rise = 2;
    p->health.fall = 3;
    snprintf(p->health.path, sizeof p->health.path, "/");
    return p;
}

void bp_destroy(backend_pool_t *p) {
    if (!p) return;
    free(p->backends);
    free(p);
}

int bp_resolve(const char *address, struct sockaddr_storage *out, socklen_t *outlen, char *err, size_t errlen) {
    char host[BP_ADDR_MAX];
    const char *port;
    const char *colon = strrchr(address, ':');
    if (!colon || colon == address || colon[1] == '\0') {
        snprintf(err, errlen, "dirección «%s» sin puerto (se espera host:puerto)", address);
        return -1;
    }
    size_t hlen = (size_t)(colon - address);
    if (address[0] == '[' && hlen >= 2 && address[hlen - 1] == ']') { /* [::1]:80 */
        memcpy(host, address + 1, hlen - 2);
        host[hlen - 2] = '\0';
    } else {
        if (hlen >= sizeof host) {
            snprintf(err, errlen, "host demasiado largo en «%s»", address);
            return -1;
        }
        memcpy(host, address, hlen);
        host[hlen] = '\0';
    }
    port = colon + 1;
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *res = NULL;
    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0 || !res) {
        snprintf(err, errlen, "no se pudo resolver «%s»: %s", address, gai_strerror(rc));
        return -1;
    }
    memcpy(out, res->ai_addr, res->ai_addrlen);
    *outlen = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return 0;
}

int bp_add_backend(backend_pool_t *p, const char *address, int weight, char *err, size_t errlen) {
    if (weight < 1 || weight > 1000) {
        snprintf(err, errlen, "peso %d fuera de rango (1-1000) en «%s»", weight, address);
        return -1;
    }
    backend_t *grown = realloc(p->backends, (size_t)(p->count + 1) * sizeof *grown);
    if (!grown) {
        snprintf(err, errlen, "sin memoria");
        return -1;
    }
    p->backends = grown;
    backend_t *b = &p->backends[p->count];
    memset(b, 0, sizeof *b);
    if (bp_resolve(address, &b->addr, &b->addrlen, err, errlen) != 0) return -1;
    snprintf(b->address, sizeof b->address, "%s", address);
    snprintf(b->name, sizeof b->name, "%s", address);
    b->weight = weight;
    atomic_store(&b->up_local, 1);
    p->count++;
    /* realloc pudo mover el arreglo: los punteros `up` locales se recalculan. */
    for (int i = 0; i < p->count; i++) p->backends[i].up = &p->backends[i].up_local;
    return 0;
}

int bp_available(const backend_t *b, int64_t now_ms) {
    return atomic_load_explicit(b->up, memory_order_relaxed) && b->down_until_ms <= now_ms;
}

static backend_t *pick_round_robin(backend_pool_t *p, int64_t now) {
    for (int i = 0; i < p->count; i++) {
        backend_t *b = &p->backends[(p->cursor + (unsigned)i) % (unsigned)p->count];
        if (bp_available(b, now)) {
            p->cursor = (unsigned)((b - p->backends) + 1) % (unsigned)p->count;
            return b;
        }
    }
    return NULL;
}

/* Smooth weighted round-robin: cada vuelta todos suman su peso; gana el mayor y resta el total. */
static backend_t *pick_weighted(backend_pool_t *p, int64_t now) {
    backend_t *best = NULL;
    int total = 0;
    for (int i = 0; i < p->count; i++) {
        backend_t *b = &p->backends[i];
        if (!bp_available(b, now)) continue;
        b->current_weight += b->weight;
        total += b->weight;
        if (!best || b->current_weight > best->current_weight) best = b;
    }
    if (best) best->current_weight -= total;
    return best;
}

static backend_t *pick_least_conn(backend_pool_t *p, int64_t now) {
    backend_t *best = NULL;
    /* Empezando por el cursor, los empates se reparten en vez de ir siempre al primero. */
    for (int i = 0; i < p->count; i++) {
        backend_t *b = &p->backends[(p->cursor + (unsigned)i) % (unsigned)p->count];
        if (!bp_available(b, now)) continue;
        if (!best || b->active_conns < best->active_conns) best = b;
    }
    if (best) p->cursor = (unsigned)((best - p->backends) + 1) % (unsigned)p->count;
    return best;
}

backend_t *bp_pick(backend_pool_t *p, int64_t now_ms) {
    if (!p || p->count == 0) return NULL;
    switch (p->balance) {
    case BAL_WEIGHTED:
        return pick_weighted(p, now_ms);
    case BAL_LEAST_CONN:
        return pick_least_conn(p, now_ms);
    case BAL_ROUND_ROBIN:
    default:
        return pick_round_robin(p, now_ms);
    }
}

void bp_report_success(backend_t *b) {
    b->fails = 0;
}

void bp_report_failure(backend_pool_t *p, backend_t *b, int64_t now_ms) {
    b->failures++;
    if (++b->fails >= p->max_fails) {
        b->down_until_ms = now_ms + p->fail_timeout_ms;
        b->fails = 0; /* al volver, tiene otra vez max_fails oportunidades */
    }
}

const char *bp_balance_name(balance_t b) {
    switch (b) {
    case BAL_WEIGHTED:
        return "weighted";
    case BAL_LEAST_CONN:
        return "least_conn";
    case BAL_ROUND_ROBIN:
    default:
        return "round_robin";
    }
}

int bp_balance_from_string(const char *s, balance_t *out) {
    if (strcasecmp(s, "round_robin") == 0) *out = BAL_ROUND_ROBIN;
    else if (strcasecmp(s, "weighted") == 0) *out = BAL_WEIGHTED;
    else if (strcasecmp(s, "least_conn") == 0) *out = BAL_LEAST_CONN;
    else return -1;
    return 0;
}
