#include "config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "toml.h"

#define FAIL(...)                                                                                                      \
    do {                                                                                                               \
        snprintf(err, errlen, __VA_ARGS__);                                                                            \
        goto fail;                                                                                                     \
    } while (0)

/* Lectores con valor por defecto. Devuelven -1 si la clave existe con otro tipo. */
static int get_int(toml_table_t *t, const char *key, int def, int min, int max, int *out, char *err, size_t errlen,
                   const char *where) {
    *out = def;
    if (!t || !toml_raw_in(t, key)) return 0;
    toml_datum_t d = toml_int_in(t, key);
    if (!d.ok || d.u.i < min || d.u.i > max) {
        snprintf(err, errlen, "%s: «%s» tiene que ser un entero entre %d y %d", where, key, min, max);
        return -1;
    }
    *out = (int)d.u.i;
    return 0;
}

static int get_str(toml_table_t *t, const char *key, const char *def, char *out, size_t cap, char *err,
                   size_t errlen, const char *where) {
    snprintf(out, cap, "%s", def ? def : "");
    if (!t || !toml_raw_in(t, key)) return def ? 0 : (snprintf(err, errlen, "%s: falta «%s»", where, key), -1);
    toml_datum_t d = toml_string_in(t, key);
    if (!d.ok) {
        snprintf(err, errlen, "%s: «%s» tiene que ser un texto", where, key);
        return -1;
    }
    int too_long = strlen(d.u.s) >= cap;
    snprintf(out, cap, "%s", d.u.s);
    free(d.u.s);
    if (too_long) {
        snprintf(err, errlen, "%s: «%s» es demasiado largo", where, key);
        return -1;
    }
    return 0;
}

static int get_bool(toml_table_t *t, const char *key, int def, int *out, char *err, size_t errlen, const char *where) {
    *out = def;
    if (!t || !toml_raw_in(t, key)) return 0;
    toml_datum_t d = toml_bool_in(t, key);
    if (!d.ok) {
        snprintf(err, errlen, "%s: «%s» tiene que ser true o false", where, key);
        return -1;
    }
    *out = d.u.b;
    return 0;
}

static backend_pool_t *find_pool(backend_pool_t **pools, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (strcmp(pools[i]->name, name) == 0) return pools[i];
    return NULL;
}

static int parse_health(toml_table_t *hc, health_cfg_t *h, char *err, size_t errlen, const char *where) {
    char type[16];
    if (get_str(hc, "type", "none", type, sizeof type, err, errlen, where)) return -1;
    if (strcasecmp(type, "none") == 0) h->type = HC_NONE;
    else if (strcasecmp(type, "tcp") == 0) h->type = HC_TCP;
    else if (strcasecmp(type, "http") == 0) h->type = HC_HTTP;
    else {
        snprintf(err, errlen, "%s: health_check.type «%s» inválido (none, tcp o http)", where, type);
        return -1;
    }
    if (get_str(hc, "path", "/", h->path, sizeof h->path, err, errlen, where)) return -1;
    if (h->path[0] != '/') {
        snprintf(err, errlen, "%s: health_check.path tiene que empezar con /", where);
        return -1;
    }
    if (get_int(hc, "interval_ms", 2000, 100, 3600000, &h->interval_ms, err, errlen, where)) return -1;
    if (get_int(hc, "timeout_ms", 1000, 10, 60000, &h->timeout_ms, err, errlen, where)) return -1;
    if (get_int(hc, "rise", 2, 1, 100, &h->rise, err, errlen, where)) return -1;
    if (get_int(hc, "fall", 3, 1, 100, &h->fall, err, errlen, where)) return -1;
    return 0;
}

static proxy_config_t *build(toml_table_t *root, char *err, size_t errlen) {
    proxy_config_t *cfg = calloc(1, sizeof *cfg);
    backend_pool_t **pools = NULL;
    int npools = 0;
    if (!cfg) {
        snprintf(err, errlen, "sin memoria");
        return NULL;
    }
    cfg->router = router_create();
    if (!cfg->router) FAIL("sin memoria");

    /* [global] */
    toml_table_t *g = toml_table_in(root, "global");
    char level[16];
    if (get_int(g, "workers", 0, 0, 256, &cfg->workers, err, errlen, "[global]")) goto fail;
    if (get_int(g, "max_connections", 10000, 1, 1000000, &cfg->max_connections, err, errlen, "[global]")) goto fail;
    if (get_int(g, "idle_timeout_ms", 60000, 100, 3600000, &cfg->idle_timeout_ms, err, errlen, "[global]")) goto fail;
    if (get_int(g, "connect_timeout_ms", 3000, 10, 60000, &cfg->connect_timeout_ms, err, errlen, "[global]")) goto fail;
    if (get_str(g, "stats_socket", "", cfg->stats_socket, sizeof cfg->stats_socket, err, errlen, "[global]")) goto fail;
    if (get_str(g, "log_level", "info", level, sizeof level, err, errlen, "[global]")) goto fail;
    if (get_bool(g, "access_log", 0, &cfg->access_log, err, errlen, "[global]")) goto fail;
    cfg->log_level = log_level_from_string(level, (log_level_t)-1);
    if ((int)cfg->log_level < 0) FAIL("[global]: log_level «%s» inválido (debug, info, warn, error)", level);

    /* [[frontend]] */
    toml_array_t *fa = toml_array_in(root, "frontend");
    int nf = fa ? toml_array_nelem(fa) : 0;
    if (nf == 0) FAIL("falta al menos un [[frontend]] con «listen»");
    cfg->frontends = calloc((size_t)nf, sizeof *cfg->frontends);
    if (!cfg->frontends) FAIL("sin memoria");
    for (int i = 0; i < nf; i++) {
        toml_table_t *t = toml_table_at(fa, i);
        frontend_cfg_t *f = &cfg->frontends[i];
        char where[48];
        snprintf(where, sizeof where, "[[frontend]] n.º %d", i + 1);
        if (!t) FAIL("%s: tiene que ser una tabla", where);
        if (get_str(t, "listen", NULL, f->listen, sizeof f->listen, err, errlen, where)) goto fail;
        if (get_str(t, "name", f->listen, f->name, sizeof f->name, err, errlen, where)) goto fail;
        if (get_str(t, "proto", "http", f->proto, sizeof f->proto, err, errlen, where)) goto fail;
        if (strcmp(f->proto, "http") != 0 && strcmp(f->proto, "https") != 0) FAIL("%s: proto tiene que ser http o https", where);
        char rerr[200];
        if (bp_resolve(f->listen, &f->addr, &f->addrlen, rerr, sizeof rerr) != 0) FAIL("%s: %s", where, rerr);
        for (int j = 0; j < i; j++)
            if (strcmp(cfg->frontends[j].listen, f->listen) == 0) FAIL("%s: «%s» está repetido", where, f->listen);
        cfg->nfrontends++;
    }

    /* [[pool]] */
    toml_array_t *pa = toml_array_in(root, "pool");
    int np = pa ? toml_array_nelem(pa) : 0;
    if (np == 0) FAIL("falta al menos un [[pool]]");
    pools = calloc((size_t)np, sizeof *pools);
    if (!pools) FAIL("sin memoria");
    for (int i = 0; i < np; i++) {
        toml_table_t *t = toml_table_at(pa, i);
        char name[CFG_NAME_MAX], bal[24], where[96];
        snprintf(where, sizeof where, "[[pool]] n.º %d", i + 1);
        if (!t) FAIL("%s: tiene que ser una tabla", where);
        if (get_str(t, "name", NULL, name, sizeof name, err, errlen, where)) goto fail;
        snprintf(where, sizeof where, "[[pool]] «%s»", name);
        if (find_pool(pools, npools, name)) FAIL("%s: nombre repetido", where);
        if (get_str(t, "balance", "round_robin", bal, sizeof bal, err, errlen, where)) goto fail;
        balance_t b;
        if (bp_balance_from_string(bal, &b) != 0) FAIL("%s: balance «%s» inválido (round_robin, weighted, least_conn)", where, bal);
        backend_pool_t *pool = bp_create(name, b);
        if (!pool) FAIL("sin memoria");
        pools[npools++] = pool;
        router_own_pool(cfg->router, pool); /* desde ya, el router lo libera */
        if (get_int(t, "max_fails", 3, 1, 1000, &pool->max_fails, err, errlen, where)) goto fail;
        if (get_int(t, "fail_timeout_ms", 10000, 100, 3600000, &pool->fail_timeout_ms, err, errlen, where)) goto fail;
        if (parse_health(toml_table_in(t, "health_check"), &pool->health, err, errlen, where)) goto fail;

        toml_array_t *ba = toml_array_in(t, "backend");
        int nb = ba ? toml_array_nelem(ba) : 0;
        if (nb == 0) FAIL("%s: necesita al menos un [[pool.backend]]", where);
        for (int j = 0; j < nb; j++) {
            toml_table_t *bt = toml_table_at(ba, j);
            char addr[BP_ADDR_MAX], bname[BP_NAME_MAX], bwhere[160], berr[200];
            int weight;
            snprintf(bwhere, sizeof bwhere, "%s, backend n.º %d", where, j + 1);
            if (!bt) FAIL("%s: tiene que ser una tabla", bwhere);
            if (get_str(bt, "address", NULL, addr, sizeof addr, err, errlen, bwhere)) goto fail;
            if (get_int(bt, "weight", 1, 1, 1000, &weight, err, errlen, bwhere)) goto fail;
            if (get_str(bt, "name", addr, bname, sizeof bname, err, errlen, bwhere)) goto fail;
            if (bp_add_backend(pool, addr, weight, berr, sizeof berr) != 0) FAIL("%s: %s", bwhere, berr);
            snprintf(pool->backends[pool->count - 1].name, BP_NAME_MAX, "%s", bname);
        }
    }

    /* [[route]] */
    toml_array_t *ra = toml_array_in(root, "route");
    int nr = ra ? toml_array_nelem(ra) : 0;
    if (nr == 0) FAIL("falta al menos un [[route]]");
    for (int i = 0; i < nr; i++) {
        toml_table_t *t = toml_table_at(ra, i);
        char host[256], pname[CFG_NAME_MAX], where[48], rerr[200];
        snprintf(where, sizeof where, "[[route]] n.º %d", i + 1);
        if (!t) FAIL("%s: tiene que ser una tabla", where);
        if (get_str(t, "host", NULL, host, sizeof host, err, errlen, where)) goto fail;
        if (get_str(t, "pool", NULL, pname, sizeof pname, err, errlen, where)) goto fail;
        for (char *c = host; *c; c++) *c = (char)((*c >= 'A' && *c <= 'Z') ? *c + 32 : *c);
        backend_pool_t *pool = find_pool(pools, npools, pname);
        if (!pool) FAIL("%s: el pool «%s» no existe", where, pname);
        if (router_add(cfg->router, host, pool, rerr, sizeof rerr) != 0) FAIL("%s: %s", where, rerr);
    }

    /* Ids globales de backend: el mismo orden en cualquier proceso que lea este archivo. */
    int id = 0;
    for (int i = 0; i < npools; i++)
        for (int j = 0; j < pools[i]->count; j++) pools[i]->backends[j].id = id++;
    cfg->nbackends = id;
    free(pools);
    return cfg;

fail:
    free(pools);
    config_free(cfg);
    return NULL;
}

proxy_config_t *config_load_string(const char *text, char *err, size_t errlen) {
    char terr[200];
    char *copy = strdup(text); /* toml_parse modifica el buffer */
    if (!copy) {
        snprintf(err, errlen, "sin memoria");
        return NULL;
    }
    toml_table_t *root = toml_parse(copy, terr, sizeof terr);
    free(copy);
    if (!root) {
        snprintf(err, errlen, "TOML inválido: %s", terr);
        return NULL;
    }
    proxy_config_t *cfg = build(root, err, errlen);
    toml_free(root);
    return cfg;
}

proxy_config_t *config_load_file(const char *path, char *err, size_t errlen) {
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(err, errlen, "no se pudo abrir «%s»: %s", path, strerror(errno));
        return NULL;
    }
    char terr[200];
    toml_table_t *root = toml_parse_file(f, terr, sizeof terr);
    fclose(f);
    if (!root) {
        snprintf(err, errlen, "%s: TOML inválido: %s", path, terr);
        return NULL;
    }
    proxy_config_t *cfg = build(root, err, errlen);
    toml_free(root);
    return cfg;
}

void config_free(proxy_config_t *cfg) {
    if (!cfg) return;
    free(cfg->frontends);
    router_release(cfg->router);
    free(cfg);
}

void config_for_each_backend(proxy_config_t *cfg, void (*fn)(backend_pool_t *, backend_t *, void *), void *arg) {
    for (int i = 0; i < router_pool_count(cfg->router); i++) {
        backend_pool_t *p = router_pool_at(cfg->router, i);
        for (int j = 0; j < p->count; j++) fn(p, &p->backends[j], arg);
    }
}
