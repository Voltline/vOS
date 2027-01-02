// FILE: kernel/arch/aarch64/sigframe.h
// Signal frame layout (matches Linux and musl on aarch64)

#pragma once

#include "common.h"

#define FPSIMD_MAGIC 0x46508001U
#define SVE_MAGIC    0x53564501U

struct rt_ucontext {
    uint64_t uc_flags;
    uint64_t uc_link;
    uint64_t ss_sp;
    int32_t ss_flags;
    uint32_t ss_pad;
    uint64_t ss_size;
    uint64_t uc_sigmask[16]; // The kernel's 8-byte sigset_t, then the rest of musl's
    uint64_t pad;
    // struct sigcontext (mcontext_t)
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    uint64_t pad2;
    // Records: struct fpsimd_context, then a zero terminator
    uint8_t reserved[4096] __attribute__((aligned(16)));
} __attribute__((aligned(16)));

_Static_assert(__builtin_offsetof(struct rt_ucontext, fault_address) == 176, "mcontext offset");
_Static_assert(__builtin_offsetof(struct rt_ucontext, reserved) == 464, "__reserved offset");

struct fpsimd_context {
    uint32_t magic;
    uint32_t size;
    uint32_t fpsr;
    uint32_t fpcr;
    uint64_t vregs[64]; // q0..q31
};

// After fpsimd_context when the thread has SVE state: z0..z31, p0..p15, FFR follow (16-aligned)
struct sve_context {
    uint32_t magic;
    uint32_t size;
    uint16_t vl;
    uint16_t flags;
    uint16_t reserved[2];
};

struct rt_sigframe {
    uint32_t info[32]; // siginfo_t
    struct rt_ucontext uc;
    uint64_t fp, lr;   // Frame record that x29 points at, for unwinders
};
