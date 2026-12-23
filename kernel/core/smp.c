// FILE: kernel/core/smp.c
// SMP per-CPU management, interrupt-safe spinlocks, and OpenSBI HSM secondary hart bring-up

#include "smp.h"
#include "kernel.h"
#include "mm.h"
#include "plic.h"
#include "proc.h"
#include "syscall.h"
#include "trap.h"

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
    __asm__ __volatile__("mv tp, %0" :: "r"(hartid));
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
    if (hart_mask) {
        sbi_call((long)hart_mask, 0, 0, 0, 0, 0, 0, SBI_EID_IPI);
    }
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

// Flush stale user translations on all other harts (handled by M-mode firmware).
void smp_tlb_shootdown(void)
{
    uint64_t mask = other_harts();
    if (mask) {
        sbi_call((long)mask, 0, 0, -1, 0, 0, SBI_FID_REMOTE_SFENCE_VMA, SBI_EID_RFENCE);
    }
}

void smp_sync_instructions(void)
{
    __asm__ __volatile__("fence.i" ::: "memory");
    uint64_t mask = other_harts();
    if (mask) {
        sbi_call((long)mask, 0, 0, 0, 0, 0, SBI_FID_REMOTE_FENCE_I, SBI_EID_RFENCE);
    }
}

static volatile uint64_t barrier_gen;

// Carry out every barrier requested so far. The software interrupt flag is cleared before this
// runs, so a request made after the generation is read here interrupts the hart again.
void smp_barrier_ack(void)
{
    uint64_t gen = __atomic_load_n(&barrier_gen, __ATOMIC_ACQUIRE);
    __asm__ __volatile__("fence rw, rw\n\tfence.i" ::: "memory");
    __atomic_store_n(&smp_cpu()->barrier_seen, gen, __ATOMIC_RELEASE);
}

// Used by membarrier(). Interrupting each hart orders whatever its current thread did before
// against what the caller does afterwards; a hart that switches threads meanwhile passes through
// the scheduler's locks, which order memory as well.
void smp_barrier_all(void)
{
    __asm__ __volatile__("fence rw, rw" ::: "memory");
    uint64_t gen = __atomic_add_fetch(&barrier_gen, 1, __ATOMIC_ACQ_REL);
    uint64_t mask = other_harts();
    smp_send_ipi(mask);
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        while ((mask >> h & 1) && cpus[h].online && __atomic_load_n(&cpus[h].barrier_seen, __ATOMIC_ACQUIRE) < gen) {
            smp_barrier_ack(); // Two harts doing this at once must not wait for each other
        }
    }
    __asm__ __volatile__("fence rw, rw\n\tfence.i" ::: "memory");
}

void push_off(void)
{
    uint64_t sstatus = READ_CSR(sstatus);
    WRITE_CSR(sstatus, sstatus & ~SSTATUS_SIE);
    struct cpu *c = smp_cpu();
    if (c->noff == 0) {
        c->intena = (sstatus & SSTATUS_SIE) != 0;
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
        WRITE_CSR(sstatus, READ_CSR(sstatus) | SSTATUS_SIE);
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
    while (__atomic_exchange_n(&lk->locked, 1U, __ATOMIC_ACQUIRE) != 0) {
        __asm__ __volatile__("" ::: "memory");
    }
}

void spin_unlock(struct spinlock *lk)
{
    __atomic_store_n(&lk->locked, 0U, __ATOMIC_RELEASE);
    pop_off();
}

__attribute__((used))
static void secondary_main(uint64_t hartid)
{
    __asm__ __volatile__("mv tp, %0" :: "r"(hartid));
    trap_init();
    vmm_switch(vmm_kernel_root());
    proc_init_secondary(hartid);
    plic_init_hart(hartid);
    timer_init();

    __atomic_store_n(&cpus[hartid].online, true, __ATOMIC_RELEASE);

    for (;;) {
        smp_idle();
    }
}

// One iteration of a hart's idle loop: run a process, or sleep until an interrupt.
void smp_idle(void)
{
    WRITE_CSR(sstatus, READ_CSR(sstatus) & ~SSTATUS_SIE);
    if (!proc_run_one()) {
        // wfi also completes for interrupts that are pending while masked, so a wakeup
        // between the check above and here is not lost.
        __asm__ __volatile__("wfi");
    }
    // Open a window for pending interrupts to be taken.
    WRITE_CSR(sstatus, READ_CSR(sstatus) | SSTATUS_SIE);
    __asm__ __volatile__("nop");
    WRITE_CSR(sstatus, READ_CSR(sstatus) & ~SSTATUS_SIE);
}

__attribute__((naked))
static void secondary_boot(void)
{
    // OpenSBI HSM enters with a0 = hartid, a1 = opaque (top of secondary stack).
    __asm__ __volatile__(
        "mv tp, a0\n"
        "mv sp, a1\n"
        "j secondary_main\n"
    );
}

void smp_start_secondary_harts(uint64_t boot_hartid)
{
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        if (h == boot_hartid) {
            continue;
        }
        uint64_t stack_top = (uint64_t)(uintptr_t)&secondary_stacks[h][sizeof(secondary_stacks[h])];
        struct sbiret r = sbi_hart_start(h, (paddr_t)(uintptr_t)secondary_boot, stack_top);
        if (r.error == 0) {
            // Wait briefly for secondary hart to come online
            for (volatile uint64_t spin = 0; spin < 5000000UL; spin++) {
                if (__atomic_load_n(&cpus[h].online, __ATOMIC_ACQUIRE)) {
                    break;
                }
            }
        }
    }
}
