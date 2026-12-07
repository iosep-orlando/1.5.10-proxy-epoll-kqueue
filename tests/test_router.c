#include "cmocka_prelude.h"

#include <stdio.h>
#include <string.h>

#include "router.h"

static backend_pool_t *pool(const char *name) {
    return bp_create(name, BAL_ROUND_ROBIN);
}

static backend_pool_t *lookup(router_t *r, const char *h) {
    return router_lookup(r, h, strlen(h));
}

static void exacto_comodin_default(void **state) {
    char err[200];
    router_t *r = router_create();
    backend_pool_t *api = pool("api"), *web = pool("web"), *def = pool("def");
    assert_int_equal(router_add(r, "api.ejemplo.com", api, err, sizeof err), 0);
    assert_int_equal(router_add(r, "*.ejemplo.com", web, err, sizeof err), 0);
    assert_int_equal(router_add(r, "default", def, err, sizeof err), 0);
    assert_ptr_equal(lookup(r, "api.ejemplo.com"), api);   /* exacto gana al comodín */
    assert_ptr_equal(lookup(r, "www.ejemplo.com"), web);
    assert_ptr_equal(lookup(r, "a.b.ejemplo.com"), web);   /* cualquier profundidad */
    assert_ptr_equal(lookup(r, "ejemplo.com"), def);       /* el comodín no cubre el dominio base */
    assert_ptr_equal(lookup(r, "otro.org"), def);
    assert_ptr_equal(lookup(r, ""), def);                  /* sin Host */
    assert_int_equal(router_route_count(r), 3);
    assert_int_equal(router_pool_count(r), 3);
    router_release(r);
}

static void el_comodin_mas_especifico_gana(void **state) {
    char err[200];
    router_t *r = router_create();
    backend_pool_t *corto = pool("corto"), *largo = pool("largo");
    assert_int_equal(router_add(r, "*.com", corto, err, sizeof err), 0);
    assert_int_equal(router_add(r, "*.api.ejemplo.com", largo, err, sizeof err), 0);
    assert_ptr_equal(lookup(r, "v1.api.ejemplo.com"), largo);
    assert_ptr_equal(lookup(r, "x.com"), corto);
    router_release(r);
}

static void sin_default_devuelve_null(void **state) {
    char err[200];
    router_t *r = router_create();
    assert_int_equal(router_add(r, "a.com", pool("a"), err, sizeof err), 0);
    assert_null(lookup(r, "b.com"));
    router_release(r);
}

static void rutas_repetidas_o_invalidas(void **state) {
    char err[200];
    router_t *r = router_create();
    backend_pool_t *p = pool("p");
    assert_int_equal(router_add(r, "a.com", p, err, sizeof err), 0);
    assert_int_equal(router_add(r, "a.com", p, err, sizeof err), -1);
    assert_non_null(strstr(err, "repetida"));
    assert_int_equal(router_add(r, "default", p, err, sizeof err), 0);
    assert_int_equal(router_add(r, "default", p, err, sizeof err), -1);
    assert_int_equal(router_add(r, "*.x.com", p, err, sizeof err), 0);
    assert_int_equal(router_add(r, "*.x.com", p, err, sizeof err), -1);
    assert_int_equal(router_add(r, "a*b.com", p, err, sizeof err), -1);
    assert_int_equal(router_pool_count(r), 1); /* el mismo pool se registra una vez */
    router_release(r);
}

static void la_tabla_crece_sin_perder_rutas(void **state) {
    char err[200], host[32];
    router_t *r = router_create();
    backend_pool_t *p = pool("p");
    for (int i = 0; i < 500; i++) {
        snprintf(host, sizeof host, "h%d.ejemplo.com", i);
        assert_int_equal(router_add(r, host, p, err, sizeof err), 0);
    }
    for (int i = 0; i < 500; i++) {
        snprintf(host, sizeof host, "h%d.ejemplo.com", i);
        assert_ptr_equal(lookup(r, host), p);
    }
    assert_null(lookup(r, "h500.ejemplo.com"));
    router_release(r);
}

static void refcount_libera_al_ultimo(void **state) {
    router_t *r = router_create();
    router_retain(r); /* una conexión en vuelo */
    assert_int_equal(router_refcount(r), 2);
    router_release(r); /* la recarga suelta su referencia */
    assert_int_equal(router_refcount(r), 1);
    router_release(r); /* la conexión termina: se libera (ASan avisaría si no) */
}

static void djb2_valores_conocidos(void **state) {
    assert_int_equal(router_djb2("", 0), 5381);
    assert_int_equal(router_djb2("a", 1), 5381 * 33 + 'a');
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(exacto_comodin_default),     cmocka_unit_test(el_comodin_mas_especifico_gana),
        cmocka_unit_test(sin_default_devuelve_null),  cmocka_unit_test(rutas_repetidas_o_invalidas),
        cmocka_unit_test(la_tabla_crece_sin_perder_rutas), cmocka_unit_test(refcount_libera_al_ultimo),
        cmocka_unit_test(djb2_valores_conocidos),
    };
    return cmocka_run_group_tests_name("router", tests, NULL, NULL);
}
