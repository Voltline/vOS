// FILE: kernel/trap.h
// Supervisor-mode trap frame, CSR bitmasks, and trap entry declarations (RV64)

#pragma once

#include "common.h"

// sstatus bitmasks
#define SSTATUS_SIE        (1UL << 1)
#define SSTATUS_SPIE       (1UL << 5)
#define SSTATUS_SPP        (1UL << 8)
#define SSTATUS_FS_INITIAL (1UL << 13) // Enable user-mode FPU (rv64gc / lp64d)
#define SSTATUS_SUM        (1UL << 18) // Allow S-mode access to U-mode pages when needed

// sie bitmasks
#define SIE_SSIE (1UL << 1)
#define SIE_STIE (1UL << 5)
#define SIE_SEIE (1UL << 9)

// scause values
#define SCAUSE_INTERRUPT_BIT (1UL << 63)
#define SCAUSE_IRQ_S_SOFT    1UL
#define SCAUSE_IRQ_S_TIMER   5UL
#define SCAUSE_IRQ_S_EXT     9UL
#define SCAUSE_EXC_ECALL_U   8UL

// QEMU virt aclint-mtimer frequency is 10 MHz -> 10 ms timeslice = 100,000 ticks.
#define TIMER_INTERVAL 100000UL
#define TIMEBASE_HZ    10000000UL
#define NSEC_PER_MSEC  1000000UL

// 31 general-purpose registers + sepc + sstatus + padding (34 * 8 = 272 bytes, 16-byte aligned).
struct trap_frame {
    uint64_t ra;      // 0
    uint64_t gp;      // 8
    uint64_t tp;      // 16
    uint64_t t0;      // 24
    uint64_t t1;      // 32
    uint64_t t2;      // 40
    uint64_t t3;      // 48
    uint64_t t4;      // 56
    uint64_t t5;      // 64
    uint64_t t6;      // 72
    uint64_t a0;      // 80
    uint64_t a1;      // 88
    uint64_t a2;      // 96
    uint64_t a3;      // 104
    uint64_t a4;      // 112
    uint64_t a5;      // 120
    uint64_t a6;      // 128
    uint64_t a7;      // 136
    uint64_t s0;      // 144
    uint64_t s1;      // 152
    uint64_t s2;      // 160
    uint64_t s3;      // 168
    uint64_t s4;      // 176
    uint64_t s5;      // 184
    uint64_t s6;      // 192
    uint64_t s7;      // 200
    uint64_t s8;      // 208
    uint64_t s9;      // 216
    uint64_t s10;     // 224
    uint64_t s11;     // 232
    uint64_t sp;      // 240
    uint64_t sepc;      // 248
    uint64_t sstatus;   // 256
    uint64_t kernel_tp; // 264 (saved S-mode hartid while running in U-mode)
} __attribute__((packed));

__attribute__((naked))
__attribute__((aligned(4)))
void kernel_entry(void);

__attribute__((naked))
void trap_return(struct trap_frame *f);

void trap_init(void);
void timer_init(void);
uint64_t timer_ticks(void);
uint64_t monotonic_ns(void); // Time since boot; the unit of all sleep deadlines
void handle_trap(struct trap_frame *f);
