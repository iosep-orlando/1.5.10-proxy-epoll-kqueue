/* Corre igual contra epoll y contra kqueue (en Linux, con -Dio_backend=kqueue y libkqueue). */
#include "cmocka_prelude.h"

#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "io_event.h"

typedef struct {
    int calls;
    uint32_t events;
    void *udata;
} seen_t;

static seen_t seen;

static void record(io_loop_t *loop, uint32_t events, void *udata) {
    seen.calls++;
    seen.events |= events;
    seen.udata = udata;
}

static void reset(void) {
    memset(&seen, 0, sizeof seen);
}

static void lectura_con_udata(void **state) {
    int sv[2];
    assert_int_equal(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    io_loop_t *loop = io_loop_create(16);
    int marca = 42;
    assert_int_equal(io_loop_add(loop, sv[0], IO_READ, &marca), 0);
    reset();
    assert_int_equal(io_loop_poll(loop, 50, record), 0); /* nada todavía */
    assert_int_equal(write(sv[1], "hola", 4), 4);
    reset();
    assert_true(io_loop_poll(loop, 200, record) >= 1);
    assert_true(seen.events & IO_READ);
    assert_ptr_equal(seen.udata, &marca);
    io_loop_destroy(loop);
    close(sv[0]);
    close(sv[1]);
}

/* El corazón del proyecto: en edge-triggered, el mismo dato no se avisa dos veces. */
static void edge_triggered_avisa_una_vez(void **state) {
    int sv[2];
    assert_int_equal(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    io_loop_t *loop = io_loop_create(16);
    io_loop_add(loop, sv[0], IO_READ, NULL);
    assert_int_equal(write(sv[1], "abc", 3), 3);
    reset();
    assert_true(io_loop_poll(loop, 200, record) >= 1);
    reset();
    assert_int_equal(io_loop_poll(loop, 50, record), 0); /* sin leer, no hay aviso nuevo */
    assert_int_equal(seen.calls, 0);
    assert_int_equal(write(sv[1], "d", 1), 1); /* dato nuevo: aviso nuevo */
    reset();
    assert_true(io_loop_poll(loop, 200, record) >= 1);
    io_loop_destroy(loop);
    close(sv[0]);
    close(sv[1]);
}

static void escritura_y_cierre_del_otro_lado(void **state) {
    int sv[2];
    assert_int_equal(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    io_loop_t *loop = io_loop_create(16);
    io_loop_add(loop, sv[0], IO_READ | IO_WRITE, NULL);
    reset();
    assert_true(io_loop_poll(loop, 200, record) >= 1);
    assert_true(seen.events & IO_WRITE); /* buffer de envío vacío: se puede escribir */
    close(sv[1]);
    reset();
    for (int i = 0; i < 3 && !(seen.events & (IO_HUP | IO_READ)); i++) io_loop_poll(loop, 200, record);
    assert_true(seen.events & (IO_HUP | IO_READ)); /* el cierre se ve como HUP y/o lectura de 0 bytes */
    io_loop_destroy(loop);
    close(sv[0]);
}

static void del_deja_de_avisar_y_mod_cambia_interes(void **state) {
    int sv[2];
    assert_int_equal(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    io_loop_t *loop = io_loop_create(16);
    io_loop_add(loop, sv[0], IO_READ, NULL);
    assert_int_equal(io_loop_mod(loop, sv[0], IO_WRITE, NULL), 0);
    reset();
    assert_true(io_loop_poll(loop, 200, record) >= 1);
    assert_true(seen.events & IO_WRITE);
    assert_int_equal(io_loop_del(loop, sv[0]), 0);
    assert_int_equal(write(sv[1], "x", 1), 1);
    reset();
    assert_int_equal(io_loop_poll(loop, 50, record), 0);
    io_loop_destroy(loop);
    close(sv[0]);
    close(sv[1]);
}

static int ticks;
static void stop_at_3(io_loop_t *loop, void *arg) {
    if (++ticks == 3) io_loop_stop(loop);
}

static void run_llama_after_batch_y_para(void **state) {
    io_loop_t *loop = io_loop_create(4);
    ticks = 0;
    assert_int_equal(io_loop_run(loop, 1, record, stop_at_3, NULL), 0);
    assert_int_equal(ticks, 3);
    const char *name = io_backend_name();
    assert_true(strcmp(name, "epoll") == 0 || strcmp(name, "kqueue") == 0);
    io_loop_destroy(loop);
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(lectura_con_udata),
        cmocka_unit_test(edge_triggered_avisa_una_vez),
        cmocka_unit_test(escritura_y_cierre_del_otro_lado),
        cmocka_unit_test(del_deja_de_avisar_y_mod_cambia_interes),
        cmocka_unit_test(run_llama_after_batch_y_para),
    };
    return cmocka_run_group_tests_name(io_backend_name(), tests, NULL, NULL);
}
