// FILE: kernel/arch/riscv64/sigframe.h
// Signal frame layout (matches Linux and musl on riscv64)

#pragma once

#include "common.h"

struct rt_ucontext {
    uint64_t uc_flags;
    uint64_t uc_link;
    uint64_t ss_sp;
    int32_t ss_flags;
    uint32_t ss_pad;
    uint64_t ss_size;
    uint64_t uc_sigmask[16];
    uint64_t pad;
    uint64_t gregs[32]; // pc, x1..x31
    uint64_t fpregs[66]; // f0..f31, fcsr, then room for the Q extension
} __attribute__((aligned(16)));

struct rt_sigframe {
    uint32_t info[32]; // siginfo_t
    struct rt_ucontext uc;
};
