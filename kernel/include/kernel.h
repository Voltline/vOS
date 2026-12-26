// FILE: kernel/kernel.h
// Core kernel macros

#pragma once

#include "common.h"
#include "format.h"
#include "arch.h"

// Stop every other hart (kernel/core/smp.c): those that take the interrupt or spin on a lock
// halt there, so that a panic does not leave the rest of the system running half-broken.
void smp_panic_stop(void);

#define PANIC(fmt, ...)                                                       \
    do {                                                                      \
        printf("%sPANIC: %s:%d: " fmt "\n%s", RED, __FILE__, __LINE__,        \
               ##__VA_ARGS__, CLEAR);                                         \
        smp_panic_stop();                                                     \
        for (;;) {                                                            \
            arch_wait_for_interrupt();                                      \
        }                                                                     \
    } while (0)

