#include "cmocka_prelude.h"

#include <stdio.h>
#include <string.h>

#include "backend_pool.h"

static backend_pool_t *make(balance_t bal, int n, const int *weights) {
    char err[200], addr[32];
    backend_pool_t *p = bp_create("p", bal);
    for (int i = 0; i < n; i++) {
        snprintf(addr, sizeof addr, "127.0.0.1:%d", 9000 + i);
        assert_int_equal(bp_add_backend(p, addr, weights ? weights[i] : 1, err, sizeof err), 0);
    }
    return p;
}

static int idx(backend_pool_t *p, backend_t *b) {
    return b ? (int)(b - p->backends) : -1;
}

static void round_robin_en_orden_y_saltea_caidos(void **state) {
    backend_pool_t *p = make(BAL_ROUND_ROBIN, 3, NULL);
    int seq[6];
    for (int i = 0; i < 6; i++) seq[i] = idx(p, bp_pick(p, 0));
    int want[6] = {0, 1, 2, 0, 1, 2};
    assert_memory_equal(seq, want, sizeof want);
    atomic_store(p->backends[1].up, 0); /* el health check lo marca caído */
    for (int i = 0; i < 4; i++) assert_int_not_equal(idx(p, bp_pick(p, 0)), 1);
    bp_destroy(p);
}

static void weighted_suave_como_nginx(void **state) {
    int w[3] = {5, 1, 1};
    backend_pool_t *p = make(BAL_WEIGHTED, 3, w);
    int seq[7];
    for (int i = 0; i < 7; i++) seq[i] = idx(p, bp_pick(p, 0));
    int want[7] = {0, 0, 1, 0, 2, 0, 0}; /* a a b a c a a: reparte, no amontona */
    assert_memory_equal(seq, want, sizeof want);
    bp_destroy(p);
}

static void least_conn_elige_el_menos_cargado(void **state) {
    backend_pool_t *p = make(BAL_LEAST_CONN, 3, NULL);
    p->backends[0].active_conns = 5;
    p->backends[1].active_conns = 1;
    p->backends[2].active_conns = 3;
    assert_int_equal(idx(p, bp_pick(p, 0)), 1);
    p->backends[1].active_conns = 9;
    assert_int_equal(idx(p, bp_pick(p, 0)), 2);
    bp_destroy(p);
}

static void chequeo_pasivo_excluye_y_reincorpora(void **state) {
    backend_pool_t *p = make(BAL_ROUND_ROBIN, 2, NULL);
    p->max_fails = 2;
    p->fail_timeout_ms = 1000;
    backend_t *b0 = &p->backends[0];
    bp_report_failure(p, b0, 100);
    assert_true(bp_available(b0, 100)); /* un fallo no alcanza */
    bp_report_failure(p, b0, 100);
    assert_false(bp_available(b0, 500)); /* dos: afuera por 1 s */
    for (int i = 0; i < 4; i++) assert_int_equal(idx(p, bp_pick(p, 500)), 1);
    assert_true(bp_available(b0, 1100)); /* pasó el fail_timeout: se vuelve a probar */
    assert_int_equal(b0->failures, 2);
    bp_report_failure(p, b0, 1100);
    bp_report_success(b0); /* un éxito borra los fallos seguidos */
    assert_int_equal(b0->fails, 0);
    bp_destroy(p);
}

static void todos_caidos_devuelve_null(void **state) {
    backend_pool_t *p = make(BAL_WEIGHTED, 2, NULL);
    atomic_store(p->backends[0].up, 0);
    atomic_store(p->backends[1].up, 0);
    assert_null(bp_pick(p, 0));
    bp_destroy(p);
    backend_pool_t *vacio = bp_create("v", BAL_ROUND_ROBIN);
    assert_null(bp_pick(vacio, 0));
    bp_destroy(vacio);
}

static void direcciones_y_pesos_invalidos(void **state) {
    char err[200];
    backend_pool_t *p = bp_create("p", BAL_ROUND_ROBIN);
    assert_int_equal(bp_add_backend(p, "127.0.0.1", 1, err, sizeof err), -1);
    assert_non_null(strstr(err, "sin puerto"));
    assert_int_equal(bp_add_backend(p, "127.0.0.1:80", 0, err, sizeof err), -1);
    assert_int_equal(bp_add_backend(p, "no-existe.invalid:80", 1, err, sizeof err), -1);
    assert_int_equal(bp_add_backend(p, "[::1]:8080", 1, err, sizeof err), 0);
    assert_int_equal(p->backends[0].addr.ss_family, AF_INET6);
    bp_destroy(p);
}

static void nombres_de_balanceo(void **state) {
    balance_t b;
    assert_int_equal(bp_balance_from_string("least_conn", &b), 0);
    assert_int_equal(b, BAL_LEAST_CONN);
    assert_string_equal(bp_balance_name(BAL_WEIGHTED), "weighted");
    assert_int_equal(bp_balance_from_string("random", &b), -1);
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(round_robin_en_orden_y_saltea_caidos), cmocka_unit_test(weighted_suave_como_nginx),
        cmocka_unit_test(least_conn_elige_el_menos_cargado),   cmocka_unit_test(chequeo_pasivo_excluye_y_reincorpora),
        cmocka_unit_test(todos_caidos_devuelve_null),          cmocka_unit_test(direcciones_y_pesos_invalidos),
        cmocka_unit_test(nombres_de_balanceo),
    };
    return cmocka_run_group_tests_name("backend_pool", tests, NULL, NULL);
}
