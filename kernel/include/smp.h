// FILE: kernel/include/smp.h
// Symmetric Multiprocessing (SMP) per-CPU state, spinlocks, and OpenSBI HSM

#pragma once

#include "common.h"

#define SMP_MAX_HARTS 4

struct process;

struct cpu {
    uint64_t hartid;
    struct process *current;
    struct process *idle;
    int noff;
    bool intena;
    volatile bool online;
};

struct spinlock {
    volatile uint32_t locked;
    const char *name;
};

#define SPINLOCK_INIT(n) { .locked = 0, .name = (n) }

static inline uint64_t smp_hartid(void)
{
    uint64_t id;
    __asm__ __volatile__("mv %0, tp" : "=r"(id));
    return id < SMP_MAX_HARTS ? id : 0;
}

void smp_init_boot_hart(uint64_t hartid);
void smp_start_secondary_harts(uint64_t boot_hartid);
struct cpu *smp_cpu(void);
struct cpu *smp_cpu_by_id(uint64_t hartid);
uint64_t smp_boot_hartid(void);
int smp_online_count(void);

void push_off(void);
void pop_off(void);

void spin_init(struct spinlock *lk, const char *name);
void spin_lock(struct spinlock *lk);
void spin_unlock(struct spinlock *lk);
