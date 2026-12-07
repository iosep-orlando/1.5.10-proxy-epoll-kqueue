#ifndef IO_EVENT_INTERNAL_H
#define IO_EVENT_INTERNAL_H

#include "io_event.h"

/* Cada implementación expone su bandera de "corriendo" para el bucle común. */
volatile int *io_loop_running_flag(io_loop_t *loop);

#endif
