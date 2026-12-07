/*
 * worker: un proceso, un hilo, un event loop.
 *
 * Acepta conexiones en sus listeners (SO_REUSEPORT), lee la cabecera HTTP,
 * elige backend, conecta sin bloquear y después bombea bytes en los dos
 * sentidos hasta que alguna punta cierra. Todo en modo edge-triggered.
 */
#ifndef WORKER_H
#define WORKER_H

#include "config.h"
#include "shared.h"

/* Corre hasta recibir SIGTERM/SIGINT y terminar las conexiones en curso.
 * `cfg` pasa a ser del worker. Devuelve el código de salida del proceso. */
int worker_run(int id, const char *config_path, proxy_config_t *cfg, shared_t *shm);

#endif
