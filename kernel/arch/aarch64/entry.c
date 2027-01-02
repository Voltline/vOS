// FILE: kernel/arch/aarch64/entry.c
// EL1 exception vectors, trap entry and exit, and decoding of exception syndromes

#include "trap.h"
#include "kernel.h"
#include "kfence.h"
#include "proc.h"
#include "smp.h"

void arch_cpu_init(void);
void gic_handle_irq(bool from_user);
void handle_exception(struct trap_frame *f, uint64_t kind);
void arch_return_to_user(struct trap_frame *f);

// Every vector saves x0/x1, then the common code saves the rest of the frame. SP_EL1 is the
// kernel stack in both directions: in user mode it is the top of the thread's kernel stack,
// where trap_return() left it.
#define VECTOR(kind)                                                         \
    ".balign 0x80\n"                                                         \
    "sub sp, sp, #288\n"                                                     \
    "stp x0, x1, [sp, #0]\n"                                                 \
    "mov x1, #" #kind "\n"                                                   \
    "b exception_common\n"

__attribute__((naked, aligned(2048)))
void exception_vectors(void)
{
    __asm__ __volatile__(
        VECTOR(0) VECTOR(1) VECTOR(2) VECTOR(3)     // Current EL with SP_EL0 (unused)
        VECTOR(4) VECTOR(5) VECTOR(6) VECTOR(7)     // Current EL with SP_EL1: the kernel
        VECTOR(8) VECTOR(9) VECTOR(10) VECTOR(11)   // Lower EL, AArch64: user mode
        VECTOR(12) VECTOR(13) VECTOR(14) VECTOR(15) // Lower EL, AArch32 (unsupported)

        "exception_common:\n"
        "stp x2, x3, [sp, #16]\n"
        "stp x4, x5, [sp, #32]\n"
        "stp x6, x7, [sp, #48]\n"
        "stp x8, x9, [sp, #64]\n"
        "stp x10, x11, [sp, #80]\n"
        "stp x12, x13, [sp, #96]\n"
        "stp x14, x15, [sp, #112]\n"
        "stp x16, x17, [sp, #128]\n"
        "stp x18, x19, [sp, #144]\n"
        "stp x20, x21, [sp, #160]\n"
        "stp x22, x23, [sp, #176]\n"
        "stp x24, x25, [sp, #192]\n"
        "stp x26, x27, [sp, #208]\n"
        "stp x28, x29, [sp, #224]\n"
        "str x30, [sp, #240]\n"
        "mrs x2, elr_el1\n"
        "mrs x3, spsr_el1\n"
        "stp x2, x3, [sp, #256]\n"
        "mrs x5, tpidr_el0\n"
        "str x5, [sp, #272]\n"
        "tst x3, #0xf\n"
        "b.ne 1f\n"
        "mrs x4, sp_el0\n"
        "b 2f\n"
        "1:\n"
        "add x4, sp, #288\n"
        "2:\n"
        "str x4, [sp, #248]\n"
        "mov x0, sp\n"
        "bl handle_exception\n"
        "mov x0, sp\n"
        "b trap_return\n"
    );
}

// Restore the frame at x0 and return from the exception. Also the first entry of a new thread
// into user mode.
__attribute__((naked))
void trap_return(struct trap_frame *f)
{
    __asm__ __volatile__(
        "msr daifset, #3\n"
        "mov x19, x0\n"
        "ldr x1, [x19, #264]\n"
        "tst x1, #0xf\n"
        "b.ne 1f\n"
        "bl arch_return_to_user\n"
        "ldr x2, [x19, #248]\n"
        "msr sp_el0, x2\n"
        "1:\n"
        "mov sp, x19\n"
        "ldp x2, x3, [sp, #256]\n"
        "msr elr_el1, x2\n"
        "msr spsr_el1, x3\n"
        "ldr x4, [sp, #272]\n"
        "msr tpidr_el0, x4\n"
        "ldp x0, x1, [sp, #0]\n"
        "ldp x2, x3, [sp, #16]\n"
        "ldp x4, x5, [sp, #32]\n"
        "ldp x6, x7, [sp, #48]\n"
        "ldp x8, x9, [sp, #64]\n"
        "ldp x10, x11, [sp, #80]\n"
        "ldp x12, x13, [sp, #96]\n"
        "ldp x14, x15, [sp, #112]\n"
        "ldp x16, x17, [sp, #128]\n"
        "ldp x18, x19, [sp, #144]\n"
        "ldp x20, x21, [sp, #160]\n"
        "ldp x22, x23, [sp, #176]\n"
        "ldp x24, x25, [sp, #192]\n"
        "ldp x26, x27, [sp, #208]\n"
        "ldp x28, x29, [sp, #224]\n"
        "ldr x30, [sp, #240]\n"
        "add sp, sp, #288\n"
        "eret\n"
    );
}

// Single step: MDSCR_EL1.SS is on only while a stepping thread runs in user mode.
void arch_return_to_user(struct trap_frame *f)
{
    uint64_t mdscr = READ_SYSREG(mdscr_el1);
    bool want = proc_current()->stepping;
    if (want != ((mdscr & 1) != 0)) {
        WRITE_SYSREG(mdscr_el1, want ? mdscr | 1 : mdscr & ~1UL);
        arch_isb();
    }
    if (!want) {
        f->pstate &= ~PSTATE_SS;
    }
}

void arch_trap_init(void)
{
    arch_cpu_init();
    WRITE_SYSREG(vbar_el1, (uintptr_t)exception_vectors);
    arch_isb();
}

void arch_timer_set(uint64_t at)
{
    WRITE_SYSREG(cntv_cval_el0, at);
    arch_isb();
}

void arch_timer_init(void)
{
    WRITE_SYSREG(cntv_ctl_el0, 1); // Enabled, not masked
    arch_isb();
    arch_irq_enable();
}

// Exception classes (ESR_EL1.EC)
#define EC_UNKNOWN     0x00
#define EC_SVE         0x19
#define EC_SVC64       0x15
#define EC_IABT_LOWER  0x20
#define EC_PC_ALIGN    0x22
#define EC_DABT_LOWER  0x24
#define EC_SP_ALIGN    0x26
#define EC_BKPT_LOWER  0x30
#define EC_STEP_LOWER  0x32
#define EC_BRK64       0x3c

static enum user_fault abort_kind(uint64_t esr, bool instruction)
{
    uint64_t fsc = esr & 0x3f;
    if (fsc == 0x21) {
        return FAULT_ALIGN;
    }
    if (fsc == 0x10 || (fsc >= 0x14 && fsc <= 0x17)) {
        return FAULT_BUS; // Synchronous external abort
    }
    if (instruction) {
        return FAULT_PAGE_EXEC;
    }
    bool cache_op = (esr & (1UL << 8)) != 0; // DC/IC on a page: a read, as Linux treats it
    return (esr & (1UL << 6)) && !cache_op ? FAULT_PAGE_WRITE : FAULT_PAGE_READ;
}

static void user_sync(struct trap_frame *f, uint64_t esr, uint64_t far)
{
    switch (esr >> 26) {
    case EC_SVC64: // ELR_EL1 is already past the svc
        trap_syscall(f);
        break;
    case EC_SVE: // First SVE instruction: give the thread its registers and run it again
        if (!arch_sve_trap(proc_current())) {
            trap_user_fault(f, FAULT_ILLEGAL, f->pc);
        }
        break;
    case EC_DABT_LOWER:
        trap_user_fault(f, abort_kind(esr, false), far);
        break;
    case EC_IABT_LOWER:
        trap_user_fault(f, abort_kind(esr, true), far);
        break;
    case EC_PC_ALIGN:
        trap_user_fault(f, FAULT_ALIGN, f->pc);
        break;
    case EC_SP_ALIGN:
        trap_user_fault(f, FAULT_ALIGN, f->sp);
        break;
    case EC_BRK64:
    case EC_BKPT_LOWER:
    case EC_STEP_LOWER:
        trap_user_fault(f, FAULT_BREAKPOINT, f->pc);
        break;
    default:
        trap_user_fault(f, FAULT_ILLEGAL, f->pc);
        break;
    }
}

void handle_exception(struct trap_frame *f, uint64_t kind)
{
    bool from_user = (f->pstate & PSTATE_MODE_MASK) == 0;
    uint64_t esr = READ_SYSREG(esr_el1);
    uint64_t far = READ_SYSREG(far_el1);
    if (kind != 4 && kind != 5 && kind != 8 && kind != 9) {
        PANIC("unexpected exception vector %lu esr=%lx elr=%lx far=%lx", kind, esr, f->pc, far);
    }
    trap_enter(f, from_user);
    if (kind == 5 || kind == 9) {
        gic_handle_irq(from_user);
    } else if (!from_user) {
        uint64_t ec = (esr >> 26) & 0x3fUL;
        if (ec == 0x25 || ec == 0x21) {
            bool is_write = (ec == 0x25) && ((esr & (1UL << 6)) != 0);
            if (kfence_handle_fault(far, is_write, f->pc)) {
                trap_exit(f, from_user);
                return;
            }
        }
        PANIC("kernel fault esr=%lx far=%lx elr=%lx spsr=%lx (cpu=%lu)",
              esr, far, f->pc, f->pstate, smp_hartid());
    } else {
        user_sync(f, esr, far);
    }
    trap_exit(f, from_user);
}
