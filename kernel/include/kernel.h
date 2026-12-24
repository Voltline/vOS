// FILE: kernel/kernel.h
// Core kernel macros

#pragma once

#include "common.h"
#include "format.h"
#include "arch.h"

#define PANIC(fmt, ...)                                                       \
    do {                                                                      \
        printf("%sPANIC: %s:%d: " fmt "\n%s", RED, __FILE__, __LINE__,        \
               ##__VA_ARGS__, CLEAR);                                         \
        for (;;) {                                                            \
            arch_wait_for_interrupt();                                      \
        }                                                                     \
    } while (0)

