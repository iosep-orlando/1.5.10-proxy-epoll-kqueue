/* Parte común a las dos implementaciones: el bucle y la parada. */
#include "io_event.h"
#include "io_event_internal.h"

#include <errno.h>

int io_loop_run(io_loop_t *loop, int timeout_ms, io_handler_fn handler, io_batch_fn after_batch, void *arg) {
    *io_loop_running_flag(loop) = 1;
    while (*io_loop_running_flag(loop)) {
        int n = io_loop_poll(loop, timeout_ms, handler);
        if (n < 0 && errno != EINTR) return -1;
        if (after_batch) after_batch(loop, arg);
    }
    return 0;
}

void io_loop_stop(io_loop_t *loop) {
    *io_loop_running_flag(loop) = 0;
}
