/*
 * stats: una foto en JSON de lo que está pasando, por un socket UNIX.
 *
 *   socat - UNIX-CONNECT:/tmp/proxy.sock     (o)     nc -U /tmp/proxy.sock
 *
 * El proceso maestro lee los contadores de la memoria compartida (los
 * escriben los workers) y responde la foto al conectarse. No pasa por HTTP:
 * así no queda expuesto en los puertos públicos del proxy.
 */
#ifndef STATS_H
#define STATS_H

#include <stddef.h>

#include "shared.h"

/* Escribe el JSON en `out`. Devuelve los bytes escritos (o los que harían falta). */
size_t stats_render_json(shared_t *shm, char *out, size_t cap);

/* Socket UNIX para el maestro. Devuelve el fd o -1. */
int stats_listen(const char *path, char *err, size_t errlen);
/* Atiende una conexión: acepta, escribe la foto y cierra. */
void stats_serve_one(int lfd, shared_t *shm);

#endif
