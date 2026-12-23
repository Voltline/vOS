// FILE: kernel/trap.c
// Supervisor-mode trap entry, U/S-mode stack swap, timer IRQ, and exception dispatch (RV64)

#include "trap.h"
#include "kernel.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"

static volatile uint64_t ticks = 0;

// sscratch protocol:
//   - In U-mode: sscratch holds the current process's kernel stack top.
//   - In S-mode: sscratch holds 0.
__attribute__((naked))
__attribute__((aligned(4)))
void kernel_entry(void)
{
    __asm__ __volatile__(
        "csrrw sp, sscratch, sp\n"
        "bnez sp, 1f\n"
        // Came from S-mode: swap back to the active kernel stack.
        "csrrw sp, sscratch, sp\n"
        "1:\n"
        "addi sp, sp, -272\n"
        "sd ra, 0(sp)\n"
        "sd gp, 8(sp)\n"
        "sd tp, 16(sp)\n"
        "sd t0, 24(sp)\n"
        "sd t1, 32(sp)\n"
        "sd t2, 40(sp)\n"
        "sd t3, 48(sp)\n"
        "sd t4, 56(sp)\n"
        "sd t5, 64(sp)\n"
        "sd t6, 72(sp)\n"
        "sd a0, 80(sp)\n"
        "sd a1, 88(sp)\n"
        "sd a2, 96(sp)\n"
        "sd a3, 104(sp)\n"
        "sd a4, 112(sp)\n"
        "sd a5, 120(sp)\n"
        "sd a6, 128(sp)\n"
        "sd a7, 136(sp)\n"
        "sd s0, 144(sp)\n"
        "sd s1, 152(sp)\n"
        "sd s2, 160(sp)\n"
        "sd s3, 168(sp)\n"
        "sd s4, 176(sp)\n"
        "sd s5, 184(sp)\n"
        "sd s6, 192(sp)\n"
        "sd s7, 200(sp)\n"
        "sd s8, 208(sp)\n"
        "sd s9, 216(sp)\n"
        "sd s10, 224(sp)\n"
        "sd s11, 232(sp)\n"

        // Save original sp: if from U-mode it is in sscratch; if from S-mode sscratch is 0.
        "csrr t0, sscratch\n"
        "bnez t0, 2f\n"
        "addi t0, sp, 272\n"
        "j 3f\n"
        "2:\n"
        // Came from U-mode: restore S-mode hartid into tp from trap_frame.kernel_tp.
        "ld tp, 264(sp)\n"
        "3:\n"
        "sd t0, 240(sp)\n"
        // Mark that we are now executing in S-mode.
        "csrw sscratch, zero\n"

        "csrr t0, sepc\n"
        "sd t0, 248(sp)\n"
        "csrr t0, sstatus\n"
        "sd t0, 256(sp)\n"

        "mv a0, sp\n"
        "call handle_trap\n"

        "mv a0, sp\n"
        "tail trap_return\n"
    );
}

// Restore full trap_frame pointed to by a0 and return via sret (used both for
// normal trap exit and initial entry into a newly spawned U-mode process).
__attribute__((naked))
void trap_return(struct trap_frame *f)
{
    __asm__ __volatile__(
        // Disable S-mode interrupts across CSR/register restore; sret atomically
        // restores SIE from SPIE when leaving trap_return.
        "csrci sstatus, 2\n"
        "mv sp, a0\n"
        "ld t0, 248(sp)\n"
        "csrw sepc, t0\n"
        "ld t0, 256(sp)\n"
        "andi t1, t0, ~2\n"
        "csrw sstatus, t1\n"

        // If returning to U-mode (SPP == 0), save S-mode tp (hartid) into
        // trap_frame.kernel_tp and set sscratch = kernel stack top (sp + 272).
        // If returning to S-mode (SPP == 1), keep sscratch = 0 and preserve S-mode tp.
        "andi t1, t0, 0x100\n"
        "bnez t1, 1f\n"
        "sd tp, 264(sp)\n"
        "addi t2, sp, 272\n"
        "csrw sscratch, t2\n"
        "ld tp, 16(sp)\n"
        "j 2f\n"
        "1:\n"
        "csrw sscratch, zero\n"
        "2:\n"

        "ld ra, 0(sp)\n"
        "ld gp, 8(sp)\n"
        "ld t0, 24(sp)\n"
        "ld t1, 32(sp)\n"
        "ld t2, 40(sp)\n"
        "ld t3, 48(sp)\n"
        "ld t4, 56(sp)\n"
        "ld t5, 64(sp)\n"
        "ld t6, 72(sp)\n"
        "ld a0, 80(sp)\n"
        "ld a1, 88(sp)\n"
        "ld a2, 96(sp)\n"
        "ld a3, 104(sp)\n"
        "ld a4, 112(sp)\n"
        "ld a5, 120(sp)\n"
        "ld a6, 128(sp)\n"
        "ld a7, 136(sp)\n"
        "ld s0, 144(sp)\n"
        "ld s1, 152(sp)\n"
        "ld s2, 160(sp)\n"
        "ld s3, 168(sp)\n"
        "ld s4, 176(sp)\n"
        "ld s5, 184(sp)\n"
        "ld s6, 192(sp)\n"
        "ld s7, 200(sp)\n"
        "ld s8, 208(sp)\n"
        "ld s9, 216(sp)\n"
        "ld s10, 224(sp)\n"
        "ld s11, 232(sp)\n"
        "ld sp, 240(sp)\n"
        "sret\n"
    );
}

void trap_init(void)
{
    WRITE_CSR(sscratch, 0);
    WRITE_CSR(stvec, (uintptr_t)kernel_entry);
}

void timer_init(void)
{
    sbi_set_timer(read_time() + TIMER_INTERVAL);
    WRITE_CSR(sie, READ_CSR(sie) | SIE_STIE);
    WRITE_CSR(sstatus, READ_CSR(sstatus) | SSTATUS_SIE);
}

uint64_t timer_ticks(void)
{
    return ticks;
}

void handle_trap(struct trap_frame *f)
{
    uint64_t scause = READ_CSR(scause);
    uint64_t stval = READ_CSR(stval);

    if (scause & SCAUSE_INTERRUPT_BIT) {
        uint64_t irq = scause & ~SCAUSE_INTERRUPT_BIT;
        if (irq == SCAUSE_IRQ_S_TIMER) {
            if (smp_hartid() == smp_boot_hartid()) {
                __atomic_fetch_add(&ticks, 1, __ATOMIC_RELAXED);
                proc_tick(ticks);
            }
            sbi_set_timer(read_time() + TIMER_INTERVAL);
            proc_yield();
            if ((f->sstatus & SSTATUS_SPP) == 0) {
                signal_deliver(f);
            }
            return;
        }
        PANIC("unexpected interrupt irq=%lu, sepc=%lx, sstatus=%lx",
              irq, f->sepc, f->sstatus);
    }

    if (scause == SCAUSE_EXC_ECALL_U) {
        f->sepc += 4; // Advance past the 4-byte ecall instruction.
        syscall_dispatch(f);
        if ((f->sstatus & SSTATUS_SPP) == 0) {
            signal_deliver(f);
        }
        return;
    }

    PANIC("unexpected exception scause=%lx, stval=%lx, sepc=%lx, sstatus=%lx (hart=%lu)",
          scause, stval, f->sepc, f->sstatus, smp_hartid());
}
