/*
 * shared: la memoria que comparten el proceso maestro y los workers.
 *
 * Se reserva con mmap(MAP_SHARED) ANTES de los fork(), así todos ven las
 * mismas páginas. Solo contiene contadores y banderas atómicas: nadie toma
 * locks entre procesos.
 *
 *   - Estado de health de cada backend: lo escribe el hilo de health del
 *     maestro, lo leen los workers al elegir backend.
 *   - Contadores por worker y por backend: los escriben los workers, los lee
 *     el maestro para el endpoint de estadísticas.
 *
 * La tabla de backends es doble: la recarga escribe la tabla libre y después
 * cambia `generation`. Las conexiones en vuelo con la config vieja siguen
 * apuntando a la tabla vieja, que nadie pisa.
 */
#ifndef SHARED_H
#define SHARED_H

#include <stdatomic.h>
#include <stdint.h>
#include <sys/types.h>

#include "backend_pool.h"
#include "config.h"

#define SHM_MAX_WORKERS 64
#define SHM_MAX_BACKENDS 256

typedef struct {
    _Atomic int pid;
    _Atomic uint64_t accepted;     /* conexiones aceptadas */
    _Atomic uint64_t active;       /* conexiones abiertas ahora */
    _Atomic uint64_t requests;     /* peticiones HTTP reenviadas */
    _Atomic uint64_t bytes_in;     /* cliente → backend */
    _Atomic uint64_t bytes_out;    /* backend → cliente */
    _Atomic uint64_t resp_400;     /* petición malformada */
    _Atomic uint64_t resp_431;     /* cabecera demasiado grande */
    _Atomic uint64_t resp_502;     /* sin ruta o sin backend disponible */
    _Atomic uint64_t resp_503;     /* sin capacidad (conexiones o buffers) */
    _Atomic uint64_t resp_504;     /* el backend no aceptó la conexión a tiempo */
    _Atomic uint64_t timeouts;     /* conexiones cerradas por inactividad */
    _Atomic uint64_t config_generation;
} worker_stats_t;

typedef struct {
    char pool[BP_NAME_MAX];
    char name[BP_NAME_MAX];
    char address[BP_ADDR_MAX];
    int health_checked;            /* 0 si el pool no tiene health check activo */
    _Atomic int up;                /* 1 = disponible según el chequeo activo */
    _Atomic uint64_t requests;
    _Atomic uint64_t failures;     /* conexiones fallidas (chequeo pasivo) */
    _Atomic int64_t active;
    _Atomic uint64_t checks_ok;
    _Atomic uint64_t checks_failed;
} backend_shared_t;

typedef struct {
    int64_t started_at_ms;
    int nworkers;
    char io_backend[8];
    worker_stats_t workers[SHM_MAX_WORKERS];
    _Atomic uint64_t generation;   /* cambia con cada recarga exitosa */
    int nbackends[2];
    backend_shared_t backends[2][SHM_MAX_BACKENDS];
} shared_t;

shared_t *shared_create(void);
void shared_destroy(shared_t *shm);

/* Tabla de backends de una generación (0 o 1 según la paridad). */
backend_shared_t *shared_backends(shared_t *shm, uint64_t generation);

/* Copia nombres y direcciones de la config a la tabla de `generation` y la
 * deja con todos los backends arriba. Devuelve -1 si hay más de SHM_MAX_BACKENDS. */
int shared_publish_config(shared_t *shm, uint64_t generation, proxy_config_t *cfg);

/* Hace que cada backend de la config lea su estado de la tabla compartida. */
void shared_attach_config(shared_t *shm, uint64_t generation, proxy_config_t *cfg);

int64_t now_ms(void);

#endif
