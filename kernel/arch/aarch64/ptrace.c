// FILE: kernel/arch/aarch64/ptrace.c
// ptrace register sets (user_pt_regs, user_fpsimd_state, NT_ARM_SVE), and single step with the hardware's
// software-step exception (MDSCR_EL1.SS, set on the way back to user mode by entry.c)

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"

#define NT_PRSTATUS 1
#define NT_PRFPREG  2
#define NT_ARM_SVE  0x405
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

// NT_ARM_SVE is struct user_sve_header, then either the NEON registers (flags 0, no SVE state
// yet) or z0..z31, p0..p15, FFR and, 16-aligned, FPSR and FPCR (flags 1)
struct user_sve_header {
    uint32_t size;
    uint32_t max_size;
    uint16_t vl;
    uint16_t max_vl;
    uint16_t flags;
    uint16_t reserved;
};
#define SVE_PT_REGS_SVE 1

static size_t sve_fpsr_offset(void)
{
    return (sve_regs_size() + 15) & ~15UL;
}

static size_t sve_payload(bool sve)
{
    return sve ? sve_fpsr_offset() + 8 : FPREGS_SIZE;
}

_Static_assert(sizeof(struct user_sve_header) + ((32 * 64 + 17 * 8 + 15) & ~15) + 8 <= ARCH_REGSET_WORDS * 8,
               "ARCH_REGSET_WORDS holds NT_ARM_SVE");

size_t arch_regset_size(int type)
{
    if (type == NT_ARM_SVE) {
        return sve_vl == 0 ? 0 : sizeof(struct user_sve_header) + sve_payload(true);
    }
    return type == NT_PRSTATUS ? REGS_SIZE : type == NT_PRFPREG ? FPREGS_SIZE : 0;
}

void arch_regset_get(int type, const struct trap_frame *f, const uint64_t *fp, const void *vec, uint64_t *out)
{
    if (type == NT_PRFPREG) {
        memcpy(out, fp, FPREGS_SIZE);
        return;
    }
    if (type == NT_ARM_SVE) {
        struct user_sve_header *h = (struct user_sve_header *)out;
        uint8_t *body = (uint8_t *)(h + 1);
        h->size = (uint32_t)(sizeof(*h) + sve_payload(vec != NULL));
        h->max_size = (uint32_t)(sizeof(*h) + sve_payload(true));
        h->vl = h->max_vl = (uint16_t)sve_vl;
        h->flags = vec ? SVE_PT_REGS_SVE : 0;
        if (vec) {
            memcpy(body, vec, sve_regs_size());
            memcpy(body + sve_fpsr_offset(), &fp[64], 8);
        } else {
            memcpy(body, fp, FPREGS_SIZE);
        }
        return;
    }
    memcpy(out, f->x, 31 * 8);
    out[31] = f->sp;
    out[32] = f->pc;
    out[33] = f->pstate;
}

void arch_regset_set(int type, struct trap_frame *f, uint64_t *fp, void *vec, const uint64_t *in, size_t size)
{
    if (type == NT_PRFPREG) {
        memcpy(fp, in, size);
        return;
    }
    if (type == NT_ARM_SVE) {
        const struct user_sve_header *h = (const struct user_sve_header *)in;
        const uint8_t *body = (const uint8_t *)(h + 1);
        bool sve = (h->flags & SVE_PT_REGS_SVE) != 0;
        if (size < sizeof(*h) + sve_payload(sve) || (sve && (!vec || h->vl != sve_vl))) {
            return; // A thread gets SVE state by running SVE code, not from its tracer
        }
        if (sve) {
            memcpy(vec, body, sve_regs_size());
            memcpy(&fp[64], body + sve_fpsr_offset(), 8);
            for (int i = 0; i < 32; i++) {
                memcpy(&fp[2 * i], (uint8_t *)vec + (size_t)i * sve_vl, 16);
            }
        } else {
            memcpy(fp, body, FPREGS_SIZE);
            if (vec) {
                memset(vec, 0, sve_regs_size());
                for (int i = 0; i < 32; i++) {
                    memcpy((uint8_t *)vec + (size_t)i * sve_vl, &fp[2 * i], 16);
                }
            }
        }
        return;
    }
    uint64_t all[34];
    arch_regset_get(type, f, fp, vec, all);
    memcpy(all, in, size);
    memcpy(f->x, all, 31 * 8);
    f->sp = all[31];
    f->pc = all[32];
    f->pstate = (all[33] & PSTATE_NZCV) | (f->pstate & PSTATE_SS); // Stay in user mode
}
