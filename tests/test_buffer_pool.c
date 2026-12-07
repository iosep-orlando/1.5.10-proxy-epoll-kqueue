#include "cmocka_prelude.h"

#include <string.h>

#include "buffer_pool.h"

static void reparte_hasta_agotarse_y_reutiliza(void **state) {
    buffer_pool_t *p = bpool_create(3, 16384);
    assert_non_null(p);
    char *a = bpool_acquire(p), *b = bpool_acquire(p), *c = bpool_acquire(p);
    assert_non_null(a);
    assert_non_null(b);
    assert_non_null(c);
    assert_true(b - a == 16384 && c - b == 16384); /* slots contiguos de la arena */
    assert_null(bpool_acquire(p));                  /* agotado: el proxy responde 503 */
    assert_int_equal(bpool_in_use(p), 3);
    memset(b, 0x5a, 16384); /* se puede escribir el slot entero */
    bpool_release(p, b);
    assert_ptr_equal(bpool_acquire(p), b); /* LIFO: el más reciente, todavía en caché */
    bpool_destroy(p);
}

static void ignora_punteros_ajenos(void **state) {
    buffer_pool_t *p = bpool_create(2, 4096);
    char *a = bpool_acquire(p);
    char ajeno[16];
    bpool_release(p, ajeno);  /* no es de la arena */
    bpool_release(p, a + 1);  /* no es el inicio de un slot */
    bpool_release(p, NULL);
    assert_int_equal(bpool_in_use(p), 1);
    assert_int_equal(bpool_capacity(p), 2);
    assert_int_equal(bpool_slot_size(p), 4096);
    bpool_destroy(p);
}

static void parametros_invalidos(void **state) {
    assert_null(bpool_create(0, 16384));
    assert_null(bpool_create(4, 0));
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(reparte_hasta_agotarse_y_reutiliza),
        cmocka_unit_test(ignora_punteros_ajenos),
        cmocka_unit_test(parametros_invalidos),
    };
    return cmocka_run_group_tests_name("buffer_pool", tests, NULL, NULL);
}
