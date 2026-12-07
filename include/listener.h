/*
 * listener: los sockets que escuchan en los puertos del proxy.
 *
 * Cada worker abre los suyos con SO_REUSEPORT sobre el mismo puerto: en Linux
 * el kernel reparte las conexiones nuevas entre todos (sin un accept()
 * compartido que despierte a todos los workers a la vez).
 */
#ifndef LISTENER_H
#define LISTENER_H

#include <stddef.h>

#include "config.h"

/* Abre, configura y pone a escuchar. Devuelve el fd (no bloqueante) o -1. */
int listener_open(const frontend_cfg_t *f, char *err, size_t errlen);

/* Comprueba que el puerto se pueda usar (bind sin listen) y lo suelta. */
int listener_check(const frontend_cfg_t *f, char *err, size_t errlen);

/* Utilidades de sockets compartidas con el resto del proxy. */
int set_nonblocking(int fd);
int accept_nonblocking(int lfd, struct sockaddr_storage *ss, socklen_t *len);

#endif
