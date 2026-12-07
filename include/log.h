/*
 * log: el event loop nunca escribe a disco.
 *
 * Los mensajes se copian a un ring buffer de 4096 entradas de 512 bytes y un
 * hilo aparte los escribe. Si el ring se llena (el disco no da abasto), el
 * mensaje se descarta y se cuenta: preferimos perder una línea de log antes
 * que frenar a miles de conexiones.
 */
#ifndef LOG_H
#define LOG_H

#include <stdint.h>
#include <stdio.h>

#define LOG_RING_SLOTS 4096
#define LOG_LINE_MAX 512

typedef enum { LOG_DEBUG = 0, LOG_INFO, LOG_WARN, LOG_ERROR } log_level_t;

/* Arranca el hilo escritor. `out` suele ser stderr. */
int log_init(log_level_t min_level, FILE *out);
/* En el hijo, después de fork(): el hilo escritor no se copia; se arranca otro. */
void log_after_fork(void);

/* Escribe lo pendiente y para el hilo. */
void log_shutdown(void);

void log_set_level(log_level_t level);
log_level_t log_level_from_string(const char *s, log_level_t fallback);

void log_msg(log_level_t level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
uint64_t log_dropped(void);

#define LOGD(...) log_msg(LOG_DEBUG, __VA_ARGS__)
#define LOGI(...) log_msg(LOG_INFO, __VA_ARGS__)
#define LOGW(...) log_msg(LOG_WARN, __VA_ARGS__)
#define LOGE(...) log_msg(LOG_ERROR, __VA_ARGS__)

#endif
