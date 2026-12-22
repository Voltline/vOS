// FILE: kernel/trap.h
// Supervisor-mode trap frame and entry declarations (RV64)

#pragma once

#include "common.h"

// 31 general-purpose registers (excluding x0) + 8-byte padding to maintain
// 16-byte stack alignment required by the RV64 psABI across calls.
struct trap_frame {
    uint64_t ra;
    uint64_t gp;
    uint64_t tp;
    uint64_t t0;
    uint64_t t1;
    uint64_t t2;
    uint64_t t3;
    uint64_t t4;
    uint64_t t5;
    uint64_t t6;
    uint64_t a0;
    uint64_t a1;
    uint64_t a2;
    uint64_t a3;
    uint64_t a4;
    uint64_t a5;
    uint64_t a6;
    uint64_t a7;
    uint64_t s0;
    uint64_t s1;
    uint64_t s2;
    uint64_t s3;
    uint64_t s4;
    uint64_t s5;
    uint64_t s6;
    uint64_t s7;
    uint64_t s8;
    uint64_t s9;
    uint64_t s10;
    uint64_t s11;
    uint64_t sp;
    uint64_t _pad;
} __attribute__((packed));

__attribute__((naked))
__attribute__((aligned(4)))
void kernel_entry(void);

void handle_trap(struct trap_frame *f);
