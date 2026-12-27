// FILE: kernel/include/smp.h
// Symmetric Multiprocessing (SMP) per-CPU state and spinlocks

#pragma once

#include "arch.h"

#define SMP_MAX_HARTS 8

struct process;

struct cpu {
    uint64_t hartid;
    struct process *current;
    struct process *idle;
    int noff;
    bool intena;
    // CPU time accounting, in timebase units
    uint64_t time_mark; // Time accounted for so far
    uint64_t time_user, time_sys, time_idle;
    volatile bool in_user; // The current process runs in user mode (its time is user time)
    // Timer interrupts, in timebase units
    uint64_t next_tick; // Next scheduler tick
    uint64_t timer_at;  // When the timer is programmed to interrupt
    bool in_irq; // Handling a device interrupt; must not sleep
    volatile bool online;
    volatile bool idle_waiting; // Parked waiting for an interrupt; needs an IPI to notice new work
    volatile bool resched; // A more important thread woke: switch before returning to user mode
    struct process *handoff; // Woken by sched_handoff_locked(): runs next here if still queued
    volatile uint64_t barrier_seen; // Last memory barrier request this hart has carried out
};

struct spinlock {
    volatile uint32_t locked;
    const char *name;
    const void *holder; // Where the current holder took it (for the lock statistics)
};

#define SPINLOCK_INIT(n) { .locked = 0, .name = (n) }

static inline uint64_t smp_hartid(void)
{
    uint64_t id = arch_cpu_id();
    return id < SMP_MAX_HARTS ? id : 0;
}

void smp_init_boot_hart(uint64_t hartid);
void smp_start_secondary_harts(uint64_t boot_hartid);
struct cpu *smp_cpu(void);
struct cpu *smp_cpu_by_id(uint64_t hartid);
uint64_t smp_boot_hartid(void);
int smp_online_count(void);
void smp_send_ipi(uint64_t hart_mask);
void smp_idle(void);
void smp_kick_others(void);
uint64_t smp_other_harts_mask(void);
void smp_tlb_shootdown(void);
void smp_tlb_shootdown_asid(uint16_t asid);
void smp_tlb_shootdown_asid_mask(uint64_t hart_mask, uint16_t asid);
void smp_sync_instructions(void); // After writing code that any hart may execute
// Make every other hart execute a full memory fence and instruction sync, and wait until all have.
void smp_barrier_all(void);
void smp_barrier_ack(void); // From the software interrupt handler

void push_off(void);
void pop_off(void);

void spin_init(struct spinlock *lk, const char *name);
void spin_lock(struct spinlock *lk);
void spin_unlock(struct spinlock *lk);
bool spin_trylock(struct spinlock *lk); // Takes the lock if it is free, without waiting
