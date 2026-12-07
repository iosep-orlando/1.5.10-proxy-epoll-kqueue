/*
 * Ring buffer acotado multi-productor / un consumidor (esquema de D. Vyukov):
 * cada slot tiene un número de secuencia que dice si está libre para el
 * productor `pos` (seq == pos) o listo para el consumidor (seq == pos + 1).
 * Los productores reservan posición con un CAS; nadie toma un mutex.
 */
#include "log.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    _Atomic uint64_t seq;
    char line[LOG_LINE_MAX];
} slot_t;

static slot_t ring[LOG_RING_SLOTS];
static _Atomic uint64_t head;      /* próxima posición a reservar */
static uint64_t tail;              /* solo lo toca el hilo escritor */
static _Atomic uint64_t dropped;
static _Atomic int min_level = LOG_INFO;
static _Atomic int running;
static FILE *sink;
static pthread_t writer;
static int started;

static const char *names[] = {"DEBUG", "INFO", "WARN", "ERROR"};

static int drain(void) {
    int wrote = 0;
    for (;;) {
        slot_t *s = &ring[tail % LOG_RING_SLOTS];
        if (atomic_load_explicit(&s->seq, memory_order_acquire) != tail + 1) break;
        fputs(s->line, sink);
        atomic_store_explicit(&s->seq, tail + LOG_RING_SLOTS, memory_order_release);
        tail++;
        wrote = 1;
    }
    if (wrote) fflush(sink);
    return wrote;
}

static void *writer_main(void *arg) {
    (void)arg;
    while (atomic_load(&running)) {
        if (!drain()) usleep(2000); /* vacío: dormir 2 ms */
    }
    drain();
    return NULL;
}

int log_init(log_level_t level, FILE *out) {
    if (started) return 0;
    for (uint64_t i = 0; i < LOG_RING_SLOTS; i++) atomic_store(&ring[i].seq, i);
    atomic_store(&head, 0);
    tail = 0;
    sink = out ? out : stderr;
    atomic_store(&min_level, level);
    atomic_store(&running, 1);
    if (pthread_create(&writer, NULL, writer_main, NULL) != 0) return -1;
    started = 1;
    return 0;
}

void log_after_fork(void) {
    /* Lo que estaba en el ring lo escribe el padre; el hijo empieza vacío. */
    log_level_t level = (log_level_t)atomic_load(&min_level);
    FILE *out = sink;
    started = 0;
    log_init(level, out);
}

void log_shutdown(void) {
    if (!started) return;
    atomic_store(&running, 0);
    pthread_join(writer, NULL);
    started = 0;
}

void log_set_level(log_level_t level) {
    atomic_store(&min_level, level);
}

log_level_t log_level_from_string(const char *s, log_level_t fallback) {
    if (!s) return fallback;
    for (int i = 0; i < 4; i++)
        if (strcasecmp(s, names[i]) == 0) return (log_level_t)i;
    return fallback;
}

uint64_t log_dropped(void) {
    return atomic_load(&dropped);
}

void log_msg(log_level_t level, const char *fmt, ...) {
    if ((int)level < atomic_load_explicit(&min_level, memory_order_relaxed)) return;
    char line[LOG_LINE_MAX];
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    int n = snprintf(line, sizeof line, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ [%s] pid=%d ", tm.tm_year + 1900,
                     tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L,
                     names[level], (int)getpid());
    va_list ap;
    va_start(ap, fmt);
    if (n > 0 && n < (int)sizeof line) vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    size_t len = strnlen(line, sizeof line - 2);
    line[len] = '\n';
    line[len + 1] = '\0';

    if (!started) { /* antes de log_init (o en tests): directo */
        fputs(line, stderr);
        return;
    }
    uint64_t pos = atomic_load_explicit(&head, memory_order_relaxed);
    for (;;) {
        slot_t *s = &ring[pos % LOG_RING_SLOTS];
        uint64_t seq = atomic_load_explicit(&s->seq, memory_order_acquire);
        if (seq == pos) {
            if (atomic_compare_exchange_weak_explicit(&head, &pos, pos + 1, memory_order_relaxed,
                                                      memory_order_relaxed)) {
                memcpy(s->line, line, len + 2);
                atomic_store_explicit(&s->seq, pos + 1, memory_order_release);
                return;
            }
        } else if (seq < pos) {
            atomic_fetch_add(&dropped, 1); /* ring lleno */
            return;
        } else {
            pos = atomic_load_explicit(&head, memory_order_relaxed);
        }
    }
}
