/*
 * proxy: proceso maestro.
 *
 *   maestro ── lee y valida la config, reserva la memoria compartida,
 *    │         corre el hilo de health checks y el socket de estadísticas,
 *    │         recarga con SIGHUP y relanza los workers que mueren.
 *    ├── worker 0 ─┐
 *    ├── worker 1  ├─ un event loop cada uno, mismo puerto (SO_REUSEPORT)
 *    └── worker N ─┘
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "config.h"
#include "health.h"
#include "io_event.h"
#include "listener.h"
#include "log.h"
#include "shared.h"
#include "stats.h"
#include "worker.h"

#define PROXY_VERSION "1.0.0"
#define SHUTDOWN_WAIT_MS 15000

enum { EV_SIGNALS = 1, EV_STATS = 2 };

typedef struct {
    int kind;
    int fd;
} master_ep_t;

typedef struct {
    const char *config_path;
    proxy_config_t *cfg;
    shared_t *shm;
    health_t *health;
    pid_t pids[SHM_MAX_WORKERS];
    int64_t started[SHM_MAX_WORKERS];
    int nworkers;
    master_ep_t sig, stats;
    int stopping;
} master_t;

static int sig_wr = -1;
static master_t *M; /* un maestro por proceso */

static void on_signal(int signo) {
    int saved = errno;
    char ch = signo == SIGHUP ? 'h' : signo == SIGCHLD ? 'c' : 't';
    ssize_t ignored = write(sig_wr, &ch, 1);
    (void)ignored;
    errno = saved;
}

static void usage(FILE *out) {
    fprintf(out,
            "Uso: proxy -c archivo.toml [-w workers] [-t]\n"
            "  -c  configuración TOML (obligatorio)\n"
            "  -w  cantidad de workers (pisa [global].workers; 0 = uno por CPU)\n"
            "  -t  solo valida la configuración y sale\n"
            "  -v  versión\n"
            "Señales: SIGHUP recarga la configuración sin cortar conexiones; SIGTERM apaga ordenado.\n");
}

static pid_t spawn_worker(master_t *m, int id) {
    pid_t pid = fork();
    if (pid < 0) {
        LOGE("fork: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        /* Hijo: no hereda nada del maestro salvo la config y la memoria compartida. */
        signal(SIGCHLD, SIG_DFL);
        close(m->sig.fd);
        close(sig_wr);
        if (m->stats.fd >= 0) close(m->stats.fd);
        log_after_fork();
        int rc = worker_run(id, m->config_path, m->cfg, m->shm);
        log_shutdown();
        exit(rc); /* exit y no _exit: así LeakSanitizer también revisa los workers */
    }
    m->pids[id] = pid;
    m->started[id] = now_ms();
    return pid;
}

static void reload(master_t *m) {
    char err[512];
    proxy_config_t *cfg = config_load_file(m->config_path, err, sizeof err);
    if (!cfg) {
        LOGE("recarga descartada, sigue la configuración anterior: %s", err);
        return;
    }
    if (cfg->nbackends > SHM_MAX_BACKENDS) {
        LOGE("recarga descartada: %d backends (máximo %d)", cfg->nbackends, SHM_MAX_BACKENDS);
        config_free(cfg);
        return;
    }
    int same_frontends = cfg->nfrontends == m->cfg->nfrontends;
    for (int i = 0; same_frontends && i < cfg->nfrontends; i++)
        same_frontends = strcmp(cfg->frontends[i].listen, m->cfg->frontends[i].listen) == 0;
    if (!same_frontends) LOGW("los cambios en [[frontend]] (puertos) se aplican recién al reiniciar el proxy");

    /* La tabla libre se completa antes de anunciar la generación nueva. */
    uint64_t gen = atomic_load(&m->shm->generation) + 1;
    shared_publish_config(m->shm, gen, cfg);
    atomic_store(&m->shm->generation, gen);
    health_set_config(m->health, cfg, gen);
    proxy_config_t *old = m->cfg;
    m->cfg = cfg; /* los workers que se relancen de acá en adelante heredan la nueva */
    config_free(old);
    for (int i = 0; i < m->nworkers; i++)
        if (m->pids[i] > 0) kill(m->pids[i], SIGHUP);
    LOGI("configuración recargada: generación %llu, %d rutas", (unsigned long long)gen,
         router_route_count(cfg->router));
}

static void reap(master_t *m) {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < m->nworkers; i++) {
            if (m->pids[i] != pid) continue;
            m->pids[i] = 0;
            if (m->stopping) break;
            int quick = now_ms() - m->started[i] < 1000;
            LOGW("worker %d (pid %d) terminó inesperadamente (%s %d); se relanza", i, (int)pid,
                 WIFSIGNALED(status) ? "señal" : "código", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
            if (quick) usleep(500 * 1000); /* si muere al arrancar, no relanzar en un bucle frenético */
            spawn_worker(m, i);
            break;
        }
    }
}

static void stop_all(master_t *m) {
    m->stopping = 1;
    for (int i = 0; i < m->nworkers; i++)
        if (m->pids[i] > 0) kill(m->pids[i], SIGTERM);
    int64_t until = now_ms() + SHUTDOWN_WAIT_MS;
    for (;;) {
        int alive = 0;
        for (int i = 0; i < m->nworkers; i++) {
            if (m->pids[i] <= 0) continue;
            if (waitpid(m->pids[i], NULL, WNOHANG) == m->pids[i]) m->pids[i] = 0;
            else alive++;
        }
        if (!alive) break;
        if (now_ms() > until) {
            for (int i = 0; i < m->nworkers; i++)
                if (m->pids[i] > 0) kill(m->pids[i], SIGKILL);
            until = now_ms() + 1000;
        }
        usleep(20 * 1000);
    }
}

static void on_event(io_loop_t *loop, uint32_t events, void *udata) {
    master_ep_t *ep = udata;
    master_t *m = M;
    if (ep->kind == EV_STATS) {
        stats_serve_one(ep->fd, m->shm);
        return;
    }
    char buf[32];
    ssize_t n;
    while ((n = read(ep->fd, buf, sizeof buf)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == 'h') reload(m);
            else if (buf[i] == 'c') reap(m);
            else {
                LOGI("apagando: esperando a que los workers terminen sus conexiones");
                stop_all(m);
                io_loop_stop(loop);
                return;
            }
        }
    }
}

int main(int argc, char **argv) {
    const char *path = NULL;
    int test_only = 0, workers_override = -1, opt;
    while ((opt = getopt(argc, argv, "c:w:tvh")) != -1) {
        switch (opt) {
        case 'c':
            path = optarg;
            break;
        case 'w':
            workers_override = atoi(optarg);
            break;
        case 't':
            test_only = 1;
            break;
        case 'v':
            printf("proxy %s (%s)\n", PROXY_VERSION, io_backend_name());
            return 0;
        case 'h':
            usage(stdout);
            return 0;
        default:
            usage(stderr);
            return 2;
        }
    }
    if (!path) {
        usage(stderr);
        return 2;
    }

    char err[512];
    master_t m = {.config_path = path, .stats = {.kind = EV_STATS, .fd = -1}};
    M = &m;
    m.cfg = config_load_file(path, err, sizeof err);
    if (!m.cfg) {
        fprintf(stderr, "proxy: %s\n", err);
        return 1;
    }
    if (m.cfg->nbackends > SHM_MAX_BACKENDS) {
        fprintf(stderr, "proxy: %d backends (máximo %d)\n", m.cfg->nbackends, SHM_MAX_BACKENDS);
        return 1;
    }
    for (int i = 0; i < m.cfg->nfrontends; i++)
        if (listener_check(&m.cfg->frontends[i], err, sizeof err) != 0) {
            fprintf(stderr, "proxy: %s\n", err);
            return 1;
        }
    if (test_only) {
        printf("proxy: configuración válida: %d frontends, %d rutas, %d backends\n", m.cfg->nfrontends,
               router_route_count(m.cfg->router), m.cfg->nbackends);
        config_free(m.cfg);
        return 0;
    }

    int workers = workers_override >= 0 ? workers_override : m.cfg->workers;
    if (workers == 0) workers = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (workers < 1) workers = 1;
    if (workers > SHM_MAX_WORKERS) workers = SHM_MAX_WORKERS;
    m.nworkers = workers;

    signal(SIGPIPE, SIG_IGN); /* un cliente que cierra no debe matar al proceso */
    log_init(m.cfg->log_level, stderr);

    m.shm = shared_create();
    if (!m.shm) {
        LOGE("no se pudo reservar la memoria compartida");
        return 1;
    }
    m.shm->nworkers = workers;
    shared_publish_config(m.shm, 0, m.cfg);

    int pfd[2];
    if (pipe(pfd) != 0 || set_nonblocking(pfd[0]) != 0 || set_nonblocking(pfd[1]) != 0) return 1;
    sig_wr = pfd[1];
    m.sig = (master_ep_t){.kind = EV_SIGNALS, .fd = pfd[0]};
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);

    if (m.cfg->stats_socket[0]) {
        m.stats.fd = stats_listen(m.cfg->stats_socket, err, sizeof err);
        if (m.stats.fd < 0) LOGW("sin estadísticas: %s", err);
    }

    m.health = health_start(m.shm);
    health_set_config(m.health, m.cfg, 0);

    LOGI("proxy %s: %d workers con %s, %d frontends, %d rutas, %d backends", PROXY_VERSION, workers,
         io_backend_name(), m.cfg->nfrontends, router_route_count(m.cfg->router), m.cfg->nbackends);
    for (int i = 0; i < m.cfg->nfrontends; i++) LOGI("escuchando en %s (%s)", m.cfg->frontends[i].listen, m.cfg->frontends[i].proto);
    for (int i = 0; i < workers; i++) spawn_worker(&m, i);

    io_loop_t *loop = io_loop_create(16);
    io_loop_add(loop, m.sig.fd, IO_READ, &m.sig);
    if (m.stats.fd >= 0) io_loop_add(loop, m.stats.fd, IO_READ, &m.stats);
    io_loop_run(loop, 1000, on_event, NULL, NULL);

    io_loop_destroy(loop);
    health_stop(m.health);
    if (m.stats.fd >= 0) {
        close(m.stats.fd);
        unlink(m.cfg->stats_socket);
    }
    LOGI("proxy detenido");
    log_shutdown();
    config_free(m.cfg);
    shared_destroy(m.shm);
    return 0;
}
