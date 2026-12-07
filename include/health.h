/*
 * health: chequeos activos, en un hilo aparte del proceso maestro.
 *
 * Una sola sonda por backend para todo el proxy (no una por worker). El
 * resultado se publica en la memoria compartida con histéresis:
 * `fall` fallos seguidos lo bajan y `rise` éxitos seguidos lo vuelven a subir,
 * así un error aislado no saca a un backend del balanceo.
 *
 *   tcp   alcanza con que acepte la conexión
 *   http  GET <path> y la respuesta tiene que ser 2xx o 3xx
 */
#ifndef HEALTH_H
#define HEALTH_H

#include "config.h"
#include "shared.h"

typedef struct health health_t;

health_t *health_start(shared_t *shm);
/* Le pasa la config vigente (con la generación de la tabla compartida a usar). */
void health_set_config(health_t *h, proxy_config_t *cfg, uint64_t generation);
void health_stop(health_t *h);

/* Una sonda, bloqueante con timeout. Devuelve 1 si el backend respondió bien. */
int health_probe(const backend_t *b, const health_cfg_t *hc);

#endif
