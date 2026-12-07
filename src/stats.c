#include "stats.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "listener.h"
#include "log.h"

typedef struct {
    char *p;
    size_t cap, len;
} sb_t;

static void sb_printf(sb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sb_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t room = b->len < b->cap ? b->cap - b->len : 0;
    int n = vsnprintf(room ? b->p + b->len : NULL, room, fmt, ap);
    va_end(ap);
    if (n > 0) b->len += (size_t)n;
}

/* Los nombres vienen de la config: se escapan por si traen comillas o barras. */
static void sb_json_str(sb_t *b, const char *s) {
    sb_printf(b, "\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') sb_printf(b, "\\%c", *s);
        else if ((unsigned char)*s < 0x20) sb_printf(b, "\\u%04x", *s);
        else sb_printf(b, "%c", *s);
    }
    sb_printf(b, "\"");
}

#define U(x) ((uint64_t)atomic_load(&(x)))

size_t stats_render_json(shared_t *shm, char *out, size_t cap) {
    sb_t b = {.p = out, .cap = cap};
    uint64_t gen = atomic_load(&shm->generation);
    sb_printf(&b, "{\"uptime_s\":%" PRId64 ",\"io_backend\":", (now_ms() - shm->started_at_ms) / 1000);
    sb_json_str(&b, shm->io_backend);
    sb_printf(&b, ",\"config_generation\":%" PRIu64 ",\"log_dropped\":%" PRIu64 ",\"workers\":[", gen, log_dropped());

    uint64_t tot[11] = {0};
    for (int i = 0; i < shm->nworkers; i++) {
        worker_stats_t *w = &shm->workers[i];
        uint64_t v[11] = {U(w->accepted), U(w->active),   U(w->requests), U(w->bytes_in), U(w->bytes_out), U(w->resp_400),
                          U(w->resp_431), U(w->resp_502), U(w->resp_503), U(w->resp_504), U(w->timeouts)};
        for (int k = 0; k < 11; k++) tot[k] += v[k];
        sb_printf(&b,
                  "%s{\"id\":%d,\"pid\":%d,\"accepted\":%" PRIu64 ",\"active\":%" PRIu64 ",\"requests\":%" PRIu64
                  ",\"config_generation\":%" PRIu64 "}",
                  i ? "," : "", i, atomic_load(&w->pid), v[0], v[1], v[2], U(w->config_generation));
    }
    sb_printf(&b,
              "],\"totals\":{\"accepted\":%" PRIu64 ",\"active\":%" PRIu64 ",\"requests\":%" PRIu64
              ",\"bytes_in\":%" PRIu64 ",\"bytes_out\":%" PRIu64 ",\"responses\":{\"400\":%" PRIu64
              ",\"431\":%" PRIu64 ",\"502\":%" PRIu64 ",\"503\":%" PRIu64 ",\"504\":%" PRIu64 "},\"timeouts\":%" PRIu64
              "},\"backends\":[",
              tot[0], tot[1], tot[2], tot[3], tot[4], tot[5], tot[6], tot[7], tot[8], tot[9], tot[10]);

    backend_shared_t *table = shared_backends(shm, gen);
    for (int i = 0; i < shm->nbackends[gen & 1]; i++) {
        backend_shared_t *s = &table[i];
        sb_printf(&b, "%s{\"pool\":", i ? "," : "");
        sb_json_str(&b, s->pool);
        sb_printf(&b, ",\"name\":");
        sb_json_str(&b, s->name);
        sb_printf(&b, ",\"address\":");
        sb_json_str(&b, s->address);
        const char *health = !s->health_checked ? "unchecked" : atomic_load(&s->up) ? "up" : "down";
        sb_printf(&b,
                  ",\"health\":\"%s\",\"active\":%" PRId64 ",\"requests\":%" PRIu64 ",\"failures\":%" PRIu64
                  ",\"checks_ok\":%" PRIu64 ",\"checks_failed\":%" PRIu64 "}",
                  health, (int64_t)atomic_load(&s->active), U(s->requests), U(s->failures), U(s->checks_ok),
                  U(s->checks_failed));
    }
    sb_printf(&b, "]}\n");
    return b.len;
}

int stats_listen(const char *path, char *err, size_t errlen) {
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof sa.sun_path) {
        snprintf(err, errlen, "stats_socket demasiado largo: %s", path);
        return -1;
    }
    memcpy(sa.sun_path, path, strlen(path) + 1); /* el largo ya se validó arriba */
    unlink(path); /* un socket viejo de una ejecución anterior */
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 16) != 0 || set_nonblocking(fd) != 0) {
        snprintf(err, errlen, "stats_socket %s: %s", path, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

void stats_serve_one(int lfd, shared_t *shm) {
    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) return; /* EAGAIN: no hay más */
        /* Los workers siguen contando mientras se arma el JSON: entre medir y escribir,
         * un contador puede ganar un dígito. Si no entró, se vuelve a armar con más lugar
         * (antes se enviaban `n` bytes de un buffer más chico: lectura fuera de límites). */
        size_t cap = stats_render_json(shm, NULL, 0) + 512, n = 0;
        char *buf = NULL;
        for (int tries = 0; tries < 4; tries++, cap *= 2) {
            char *grown = realloc(buf, cap);
            if (!grown) break;
            buf = grown;
            n = stats_render_json(shm, buf, cap);
            if (n < cap) break;
        }
        if (buf && n < cap) {
            size_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, n - off);
                if (w <= 0) break;
                off += (size_t)w;
            }
        }
        free(buf);
        close(fd);
    }
}
