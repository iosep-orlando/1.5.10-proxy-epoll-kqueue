/*
 * backend_pool: un grupo de servidores de destino y cómo elegir entre ellos.
 *
 *   round_robin  uno detrás de otro
 *   weighted     round-robin ponderado "suave" (el de nginx): con pesos 5,1,1
 *                reparte a,a,b,a,c,a,a en vez de a,a,a,a,a,b,c
 *   least_conn   el que tiene menos conexiones abiertas en este momento
 *
 * Un backend queda fuera de la elección si:
 *   - el chequeo activo lo marcó caído (`up` en 0; lo escribe el hilo de health), o
 *   - falló `max_fails` veces seguidas al conectar (chequeo pasivo): queda
 *     fuera durante `fail_timeout_ms` y después se lo vuelve a probar.
 */
#ifndef BACKEND_POOL_H
#define BACKEND_POOL_H

#include <stdatomic.h>
#include <stdint.h>
#include <sys/socket.h>

#define BP_NAME_MAX 64
#define BP_ADDR_MAX 128

typedef enum { BAL_ROUND_ROBIN = 0, BAL_WEIGHTED, BAL_LEAST_CONN } balance_t;
typedef enum { HC_NONE = 0, HC_TCP, HC_HTTP } health_type_t;

typedef struct {
    health_type_t type;
    char path[128];      /* para HC_HTTP */
    int interval_ms;
    int timeout_ms;
    int rise;            /* chequeos buenos seguidos para volver a estar arriba */
    int fall;            /* chequeos malos seguidos para darlo por caído */
} health_cfg_t;

typedef struct backend {
    char name[BP_NAME_MAX];
    char address[BP_ADDR_MAX]; /* "host:puerto", tal como vino en la config */
    struct sockaddr_storage addr;
    socklen_t addrlen;
    int weight;
    int id;                    /* índice global, el mismo en todos los procesos */

    _Atomic int *up;           /* estado del chequeo activo (puede vivir en memoria compartida) */
    _Atomic int up_local;      /* destino de `up` cuando no hay memoria compartida */

    /* Estado propio del worker (un solo hilo): */
    int active_conns;
    int fails;                 /* fallos de conexión seguidos (chequeo pasivo) */
    int64_t down_until_ms;     /* excluido hasta este instante */
    int current_weight;        /* para el round-robin ponderado suave */

    /* Contadores para estadísticas: */
    uint64_t requests;
    uint64_t failures;
} backend_t;

typedef struct backend_pool {
    char name[BP_NAME_MAX];
    balance_t balance;
    health_cfg_t health;
    int max_fails;
    int fail_timeout_ms;
    backend_t *backends;
    int count;
    unsigned cursor; /* round-robin */
} backend_pool_t;

backend_pool_t *bp_create(const char *name, balance_t balance);
void bp_destroy(backend_pool_t *pool);

/* Agrega un backend "host:puerto". Resuelve la dirección ahora (nunca en el event loop). */
int bp_add_backend(backend_pool_t *pool, const char *address, int weight, char *err, size_t errlen);

/* Elige un backend disponible, o NULL si están todos caídos (→ 502). */
backend_t *bp_pick(backend_pool_t *pool, int64_t now_ms);

/* ¿Puede recibir tráfico ahora? */
int bp_available(const backend_t *b, int64_t now_ms);

/* Chequeo pasivo: resultado de cada intento de conexión. */
void bp_report_success(backend_t *b);
void bp_report_failure(backend_pool_t *pool, backend_t *b, int64_t now_ms);

const char *bp_balance_name(balance_t b);
int bp_balance_from_string(const char *s, balance_t *out);

/* Parte "host:puerto" (o "[v6]:puerto") y resuelve con getaddrinfo. */
int bp_resolve(const char *address, struct sockaddr_storage *out, socklen_t *outlen, char *err, size_t errlen);

#endif
