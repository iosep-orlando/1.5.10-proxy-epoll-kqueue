#include "cmocka_prelude.h"

#include <string.h>

#include "config.h"

static const char *VALIDA = "[global]\n"
                            "workers = 2\n"
                            "stats_socket = \"/tmp/p.sock\"\n"
                            "log_level = \"warn\"\n"
                            "\n"
                            "[[frontend]]\nname = \"web\"\nlisten = \"127.0.0.1:8080\"\n"
                            "[[frontend]]\nlisten = \"127.0.0.1:8443\"\nproto = \"https\"\n"
                            "\n"
                            "[[pool]]\nname = \"api\"\nbalance = \"weighted\"\nmax_fails = 5\n"
                            "health_check = { type = \"http\", path = \"/health\", interval_ms = 500, rise = 1 }\n"
                            "  [[pool.backend]]\n  address = \"127.0.0.1:9001\"\n  weight = 3\n  name = \"api-1\"\n"
                            "  [[pool.backend]]\n  address = \"127.0.0.1:9002\"\n"
                            "[[pool]]\nname = \"web\"\n"
                            "  [[pool.backend]]\n  address = \"127.0.0.1:9003\"\n"
                            "\n"
                            "[[route]]\nhost = \"API.ejemplo.com\"\npool = \"api\"\n"
                            "[[route]]\nhost = \"default\"\npool = \"web\"\n";

static void carga_completa(void **state) {
    char err[256] = "";
    proxy_config_t *c = config_load_string(VALIDA, err, sizeof err);
    assert_non_null(c);
    assert_int_equal(c->workers, 2);
    assert_int_equal(c->max_connections, 10000); /* por defecto */
    assert_int_equal(c->log_level, LOG_WARN);
    assert_string_equal(c->stats_socket, "/tmp/p.sock");
    assert_int_equal(c->nfrontends, 2);
    assert_string_equal(c->frontends[0].name, "web");
    assert_string_equal(c->frontends[1].proto, "https");
    assert_int_equal(c->nbackends, 3);

    backend_pool_t *api = router_lookup(c->router, "api.ejemplo.com", 15); /* el host se pasa a minúsculas */
    assert_non_null(api);
    assert_string_equal(api->name, "api");
    assert_int_equal(api->balance, BAL_WEIGHTED);
    assert_int_equal(api->max_fails, 5);
    assert_int_equal(api->health.type, HC_HTTP);
    assert_string_equal(api->health.path, "/health");
    assert_int_equal(api->health.interval_ms, 500);
    assert_int_equal(api->health.fall, 3); /* por defecto */
    assert_string_equal(api->backends[0].name, "api-1");
    assert_int_equal(api->backends[0].weight, 3);
    assert_int_equal(api->backends[1].id, 1);

    backend_pool_t *web = router_lookup(c->router, "otro.com", 8);
    assert_string_equal(web->name, "web");
    assert_int_equal(web->backends[0].id, 2);
    config_free(c);
}

static void error_que(const char *toml, const char *fragmento) {
    char err[256] = "";
    proxy_config_t *c = config_load_string(toml, err, sizeof err);
    assert_null(c);
    if (!strstr(err, fragmento)) fail_msg("se esperaba «%s» en: %s", fragmento, err);
}

#define FRONT "[[frontend]]\nlisten = \"127.0.0.1:8080\"\n"
#define POOL "[[pool]]\nname = \"p\"\n[[pool.backend]]\naddress = \"127.0.0.1:9001\"\n"
#define ROUTE "[[route]]\nhost = \"default\"\npool = \"p\"\n"

static void errores_claros(void **state) {
    error_que("esto no es toml = = =", "TOML inválido");
    error_que(POOL ROUTE, "[[frontend]]");
    error_que(FRONT ROUTE, "[[pool]]");
    error_que(FRONT POOL, "[[route]]");
    error_que(FRONT POOL "[[route]]\nhost = \"default\"\npool = \"nadie\"\n", "«nadie» no existe");
    error_que(FRONT "[[pool]]\nname = \"p\"\nbalance = \"random\"\n[[pool.backend]]\naddress = \"127.0.0.1:1\"\n" ROUTE,
              "balance «random»");
    error_que(FRONT "[[pool]]\nname = \"p\"\n" ROUTE, "al menos un [[pool.backend]]");
    error_que(FRONT "[[pool]]\nname = \"p\"\n[[pool.backend]]\naddress = \"127.0.0.1:1\"\nweight = 0\n" ROUTE, "weight");
    error_que("[global]\nworkers = -1\n" FRONT POOL ROUTE, "workers");
    error_que("[global]\nlog_level = \"ruido\"\n" FRONT POOL ROUTE, "log_level");
    error_que(FRONT FRONT POOL ROUTE, "repetido");
    error_que(FRONT POOL POOL ROUTE, "nombre repetido");
    error_que(FRONT POOL ROUTE ROUTE, "repetida");
    error_que("[[frontend]]\nlisten = \"127.0.0.1:1\"\nproto = \"ftp\"\n" POOL ROUTE, "proto");
}

static void archivo_inexistente(void **state) {
    char err[256];
    assert_null(config_load_file("/no/existe.toml", err, sizeof err));
    assert_non_null(strstr(err, "no se pudo abrir"));
}

static int contados;
static void contar(backend_pool_t *p, backend_t *b, void *arg) {
    assert_int_equal(b->id, contados++);
}

static void recorre_backends_en_orden_de_id(void **state) {
    char err[256];
    proxy_config_t *c = config_load_string(VALIDA, err, sizeof err);
    contados = 0;
    config_for_each_backend(c, contar, NULL);
    assert_int_equal(contados, 3);
    config_free(c);
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(carga_completa),
        cmocka_unit_test(errores_claros),
        cmocka_unit_test(archivo_inexistente),
        cmocka_unit_test(recorre_backends_en_orden_de_id),
    };
    return cmocka_run_group_tests_name("config", tests, NULL, NULL);
}
