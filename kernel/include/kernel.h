// FILE: kernel/kernel.h
// Core kernel macros and RISC-V CSR helpers (RV64)

#pragma once

#include "common.h"
#include "format.h"

#define PANIC(fmt, ...)                                                       \
    do {                                                                      \
        printf("%sPANIC: %s:%d: " fmt "\n%s", RED, __FILE__, __LINE__,        \
               ##__VA_ARGS__, CLEAR);                                         \
        for (;;) {                                                            \
            __asm__ __volatile__("wfi");                                      \
        }                                                                     \
    } while (0)

#define READ_CSR(reg)                                                         \
    ({                                                                        \
        uint64_t __tmp;                                                       \
        __asm__ __volatile__("csrr %0, " #reg : "=r"(__tmp));                 \
        __tmp;                                                                \
    })

#define WRITE_CSR(reg, value)                                                 \
    do {                                                                      \
        uint64_t __tmp = (uint64_t)(value);                                   \
        __asm__ __volatile__("csrw " #reg ", %0" ::"r"(__tmp));               \
    } while (0)
