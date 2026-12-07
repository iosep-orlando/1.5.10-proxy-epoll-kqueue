/*
 * config: lee el TOML, lo valida entero y arma el router.
 *
 * Si algo está mal, no se aplica nada: config_load devuelve NULL con un
 * mensaje que dice qué y dónde. Por eso la recarga (SIGHUP) es segura: una
 * configuración rota deja funcionando la anterior.
 */
#ifndef CONFIG_H
#define CONFIG_H

#include <stddef.h>
#include <sys/socket.h>

#include "log.h"
#include "router.h"

#define CFG_NAME_MAX 64
#define CFG_PATH_MAX 108 /* sun_path */

typedef struct {
    char name[CFG_NAME_MAX];
    char listen[128];               /* "0.0.0.0:8080" */
    struct sockaddr_storage addr;
    socklen_t addrlen;
    char proto[8];                  /* lo que se informa en X-Forwarded-Proto */
} frontend_cfg_t;

typedef struct {
    int workers;                    /* 0 = uno por CPU */
    int max_connections;            /* por worker */
    int idle_timeout_ms;
    int connect_timeout_ms;
    char stats_socket[CFG_PATH_MAX];/* "" = sin estadísticas */
    log_level_t log_level;
    int access_log;

    frontend_cfg_t *frontends;
    int nfrontends;

    router_t *router;               /* referencia propia: se suelta en config_free */
    int nbackends;                  /* total, para la memoria compartida de health */
} proxy_config_t;

proxy_config_t *config_load_file(const char *path, char *err, size_t errlen);
proxy_config_t *config_load_string(const char *toml, char *err, size_t errlen);
void config_free(proxy_config_t *cfg);

/* Llama fn para cada backend, en el mismo orden en todos los procesos (por id). */
void config_for_each_backend(proxy_config_t *cfg, void (*fn)(backend_pool_t *, backend_t *, void *), void *arg);

#endif
