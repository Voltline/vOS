// FILE: kernel/core/smp.c
// SMP per-CPU management, interrupt-safe spinlocks, and secondary CPU bring-up

#include "smp.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "trap.h"
#include "trace.h"

static struct cpu cpus[SMP_MAX_HARTS];
static uint64_t g_boot_hartid = 0;

// Dedicated 16 KiB boot/idle stack per secondary hart
static uint8_t secondary_stacks[SMP_MAX_HARTS][16384] __attribute__((aligned(16)));

void smp_init_boot_hart(uint64_t hartid)
{
    if (hartid >= SMP_MAX_HARTS) {
        hartid = 0;
    }
    g_boot_hartid = hartid;
    memset(cpus, 0, sizeof(cpus));
    for (uint64_t i = 0; i < SMP_MAX_HARTS; i++) {
        cpus[i].hartid = i;
    }
    cpus[hartid].online = true;
    arch_set_cpu_id(hartid);
}

struct cpu *smp_cpu(void)
{
    return &cpus[smp_hartid()];
}

struct cpu *smp_cpu_by_id(uint64_t hartid)
{
    if (hartid >= SMP_MAX_HARTS) {
        hartid = 0;
    }
    return &cpus[hartid];
}

uint64_t smp_boot_hartid(void)
{
    return g_boot_hartid;
}

int smp_online_count(void)
{
    int count = 0;
    for (int i = 0; i < SMP_MAX_HARTS; i++) {
        if (cpus[i].online) {
            count++;
        }
    }
    return count;
}

void smp_send_ipi(uint64_t hart_mask)
{
    arch_send_ipi(hart_mask);
}

static uint64_t other_harts(void)
{
    uint64_t mask = 0;
    uint64_t self = smp_hartid();
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        if (h != self && cpus[h].online) {
            mask |= 1UL << h;
        }
    }
    return mask;
}

// Make other harts trap so they notice newly pending signals.
void smp_kick_others(void)
{
    smp_send_ipi(other_harts());
}

uint64_t smp_other_harts_mask(void)
{
    return other_harts();
}

// Flush stale user translations on all other harts.
void smp_tlb_shootdown(void)
{
    arch_remote_tlb_flush(other_harts());
}

void smp_tlb_shootdown_asid(uint16_t asid)
{
    arch_remote_tlb_flush_asid(other_harts(), asid);
}

void smp_tlb_shootdown_asid_mask(uint64_t hart_mask, uint16_t asid)
{
    uint64_t mask = hart_mask & other_harts();
    if (mask) {
        arch_remote_tlb_flush_asid(mask, asid);
    }
}

void smp_sync_instructions(void)
{
    arch_icache_sync_local();
    arch_remote_icache_sync(other_harts());
}

static volatile uint64_t barrier_gen;
static volatile bool panicking;

static void panic_halt(void) __attribute__((noreturn));
static void panic_halt(void)
{
    arch_irq_disable();
    for (;;) {
        arch_wait_for_interrupt();
    }
}

void smp_panic_stop(void)
{
    arch_irq_disable();
    if (__atomic_exchange_n(&panicking, true, __ATOMIC_ACQ_REL)) {
        panic_halt(); // Another hart panicked first
    }
    smp_send_ipi(other_harts());
}

// Carry out every barrier requested so far. The software interrupt flag is cleared before this
// runs, so a request made after the generation is read here interrupts the hart again.
void smp_barrier_ack(void)
{
    if (__atomic_load_n(&panicking, __ATOMIC_ACQUIRE)) {
        panic_halt();
    }
    uint64_t gen = __atomic_load_n(&barrier_gen, __ATOMIC_ACQUIRE);
    arch_mb();
    arch_icache_sync_local();
    __atomic_store_n(&smp_cpu()->barrier_seen, gen, __ATOMIC_RELEASE);
}

// Used by membarrier(). Interrupting each hart orders whatever its current thread did before
// against what the caller does afterwards; a hart that switches threads meanwhile passes through
// the scheduler's locks, which order memory as well.
void smp_barrier_all(void)
{
    arch_mb();
    uint64_t gen = __atomic_add_fetch(&barrier_gen, 1, __ATOMIC_ACQ_REL);
    uint64_t mask = other_harts();
    smp_send_ipi(mask);
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        while ((mask >> h & 1) && cpus[h].online && __atomic_load_n(&cpus[h].barrier_seen, __ATOMIC_ACQUIRE) < gen) {
            smp_barrier_ack(); // Two harts doing this at once must not wait for each other
        }
    }
    arch_mb();
    arch_icache_sync_local();
}

void push_off(void)
{
    bool enabled = arch_irq_enabled();
    arch_irq_disable();
    struct cpu *c = smp_cpu();
    if (c->noff == 0) {
        c->intena = enabled;
    }
    c->noff++;
}

void pop_off(void)
{
    struct cpu *c = smp_cpu();
    if (c->noff <= 0) {
        PANIC("pop_off: underflow on hart %lu", c->hartid);
    }
    c->noff--;
    if (c->noff == 0 && c->intena) {
        arch_irq_enable();
    }
}

void spin_init(struct spinlock *lk, const char *name)
{
    lk->locked = 0;
    lk->name = name;
}

void spin_lock(struct spinlock *lk)
{
    push_off();
    if (__atomic_exchange_n(&lk->locked, 1U, __ATOMIC_ACQUIRE) == 0) {
        lk->holder = __builtin_return_address(0);
        return;
    }
    // Contended: how long it waits, and who held it, go to the lock statistics
    uint64_t start = arch_time();
    const void *held_by = lk->holder;
    while (__atomic_exchange_n(&lk->locked, 1U, __ATOMIC_ACQUIRE) != 0) {
        __asm__ __volatile__("" ::: "memory");
        if (__atomic_load_n(&panicking, __ATOMIC_RELAXED)) {
            panic_halt(); // The panicking hart may hold it
        }
    }
    lk->holder = __builtin_return_address(0);
    lock_contended(lk->name, arch_time() - start, held_by);
}

bool spin_trylock(struct spinlock *lk)
{
    push_off();
    if (__atomic_exchange_n(&lk->locked, 1U, __ATOMIC_ACQUIRE) == 0) {
        lk->holder = __builtin_return_address(0);
        return true;
    }
    pop_off();
    return false;
}

void spin_unlock(struct spinlock *lk)
{
    __atomic_store_n(&lk->locked, 0U, __ATOMIC_RELEASE);
    pop_off();
}

void secondary_main(uint64_t hartid)
{
    arch_set_cpu_id(hartid);
    arch_trap_init();
    vmm_switch(vmm_kernel_root());
    proc_init_secondary(hartid);
    arch_irq_init_cpu(hartid);
    timer_init();

    __atomic_store_n(&cpus[hartid].online, true, __ATOMIC_RELEASE);

    for (;;) {
        smp_idle();
    }
}

// One iteration of a hart's idle loop: run a process, or sleep until an interrupt.
void smp_idle(void)
{
    arch_irq_disable();
    if (!proc_run_one()) {
        // Waiting also completes for interrupts that are pending while masked, so a wakeup
        // between the check above and here is not lost.
        arch_wait_for_interrupt();
    }
    // Open a window for pending interrupts to be taken.
    arch_irq_enable();
    arch_nop();
    arch_irq_disable();
}

void smp_start_secondary_harts(uint64_t boot_hartid)
{
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        if (h == boot_hartid) {
            continue;
        }
        uint64_t stack_top = (uint64_t)(uintptr_t)&secondary_stacks[h][sizeof(secondary_stacks[h])];
        if (arch_start_cpu(h, stack_top)) {
            // Wait briefly for secondary hart to come online
            for (volatile uint64_t spin = 0; spin < 5000000UL; spin++) {
                if (__atomic_load_n(&cpus[h].online, __ATOMIC_ACQUIRE)) {
                    break;
                }
            }
        }
    }
}
