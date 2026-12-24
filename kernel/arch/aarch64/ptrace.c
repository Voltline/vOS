// FILE: kernel/arch/aarch64/ptrace.c
// ptrace register sets (user_pt_regs, user_fpsimd_state), and single step with the hardware's
// software-step exception (MDSCR_EL1.SS, set on the way back to user mode by entry.c)

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"

#define NT_PRSTATUS 1
#define NT_PRFPREG  2
#define REGS_SIZE   (34 * 8)            // x0..x30, sp, pc, pstate
#define FPREGS_SIZE (ARCH_FP_WORDS * 8) // q0..q31, fpsr, fpcr, reserved

static struct trap_frame *user_frame(const struct process *p)
{
    return (struct trap_frame *)(uintptr_t)(p->kstack + PROC_KSTACK_SIZE - sizeof(struct trap_frame));
}

int arch_step_prepare(struct process *t, struct mm *mm, const struct trap_frame *f)
{
    (void)mm;
    (void)f;
    // The tracee is stopped, and only its tracer changes its user registers.
    user_frame(t)->pstate |= PSTATE_SS;
    t->stepping = true;
    return 0;
}

void arch_step_cancel(struct process *t, struct mm *mm)
{
    (void)mm;
    t->stepping = false;
}

bool arch_step_hit(struct trap_frame *f)
{
    (void)f;
    struct process *p = proc_current();
    if (!p->stepping) {
        return false;
    }
    p->stepping = false;
    return true;
}

size_t arch_regset_size(int type)
{
    return type == NT_PRSTATUS ? REGS_SIZE : type == NT_PRFPREG ? FPREGS_SIZE : 0;
}

void arch_regset_get(int type, const struct trap_frame *f, const uint64_t *fp, uint64_t *out)
{
    if (type == NT_PRFPREG) {
        memcpy(out, fp, FPREGS_SIZE);
        return;
    }
    memcpy(out, f->x, 31 * 8);
    out[31] = f->sp;
    out[32] = f->pc;
    out[33] = f->pstate;
}

void arch_regset_set(int type, struct trap_frame *f, uint64_t *fp, const uint64_t *in, size_t size)
{
    if (type == NT_PRFPREG) {
        memcpy(fp, in, size);
        return;
    }
    uint64_t all[34];
    arch_regset_get(type, f, fp, all);
    memcpy(all, in, size);
    memcpy(f->x, all, 31 * 8);
    f->sp = all[31];
    f->pc = all[32];
    f->pstate = (all[33] & PSTATE_NZCV) | (f->pstate & PSTATE_SS); // Stay in user mode
}
