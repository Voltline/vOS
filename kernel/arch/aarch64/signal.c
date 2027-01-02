// FILE: kernel/arch/aarch64/signal.c
// Machine context of signal frames, the rt_sigreturn trampoline, and the handler's entry state

#include "kernel.h"
#include "proc.h"
#include "sigframe.h"
#include "syscall.h"

_Static_assert(sizeof(struct fpsimd_context) + sizeof(struct sve_context) + 32 * 64 + 17 * 8 + 16 + 8 <=
                   sizeof(((struct rt_ucontext *)0)->reserved),
               "the SVE record at the 512-bit vector length fits after the NEON one");

void arch_sigframe_save(struct rt_sigframe *sf, const struct trap_frame *f)
{
    for (int i = 0; i < 31; i++) {
        sf->uc.regs[i] = f->x[i];
    }
    sf->uc.sp = f->sp;
    sf->uc.pc = f->pc;
    sf->uc.pstate = f->pstate;
    sf->fp = f->x[29];
    sf->lr = f->x[30];

    uint64_t fp[ARCH_FP_WORDS];
    arch_fp_save(fp);
    struct fpsimd_context *ctx = (struct fpsimd_context *)(void *)sf->uc.reserved;
    ctx->magic = FPSIMD_MAGIC;
    ctx->size = sizeof(*ctx);
    ctx->fpsr = (uint32_t)fp[64];
    ctx->fpcr = (uint32_t)(fp[64] >> 32);
    memcpy(ctx->vregs, fp, sizeof(ctx->vregs));
    // Then the SVE registers, for a thread that has them; the terminator after is already zero.
    struct process *p = proc_current();
    if (p->vec && sve_vl != 0) {
        arch_vec_save(p->vec);
        struct sve_context *sve = (struct sve_context *)(void *)(ctx + 1);
        sve->magic = SVE_MAGIC;
        sve->size = (uint32_t)((sizeof(*sve) + sve_regs_size() + 15) & ~15UL);
        sve->vl = (uint16_t)sve_vl;
        memcpy(sve + 1, p->vec, sve_regs_size());
    }
}

void arch_sigframe_restore(struct trap_frame *f, const struct rt_sigframe *sf)
{
    for (int i = 0; i < 31; i++) {
        f->x[i] = sf->uc.regs[i];
    }
    f->sp = sf->uc.sp;
    f->pc = sf->uc.pc;
    f->pstate = sf->uc.pstate & PSTATE_NZCV; // User mode, nothing masked

    const struct fpsimd_context *ctx = (const struct fpsimd_context *)(const void *)sf->uc.reserved;
    if (ctx->magic == FPSIMD_MAGIC && ctx->size == sizeof(*ctx)) {
        uint64_t fp[ARCH_FP_WORDS];
        memcpy(fp, ctx->vregs, sizeof(ctx->vregs));
        fp[64] = ctx->fpsr | (uint64_t)ctx->fpcr << 32;
        fp[65] = 0;
        arch_fp_restore(fp);
        // The SVE record's Z registers include the NEON ones, so they win when present.
        const struct sve_context *sve = (const struct sve_context *)(const void *)(ctx + 1);
        struct process *p = proc_current();
        if (p->vec && sve->magic == SVE_MAGIC && sve->vl == sve_vl &&
            sve->size >= sizeof(*sve) + sve_regs_size()) {
            memcpy(p->vec, sve + 1, sve_regs_size());
            arch_vec_restore(p->vec);
        }
    }
}

void arch_signal_enter(struct trap_frame *f, vaddr_t frame_va, vaddr_t handler, int sig)
{
    f->sp = frame_va;
    f->x[0] = (uint64_t)sig;
    f->x[1] = frame_va + offsetof(struct rt_sigframe, info);
    f->x[2] = frame_va + offsetof(struct rt_sigframe, uc);
    f->x[29] = frame_va + offsetof(struct rt_sigframe, fp);
    f->x[30] = USER_SIGTRAMP_VA;
    f->pc = handler;
    f->pstate &= PSTATE_NZCV;
}

void arch_sigtramp_code(void *page)
{
    uint32_t *code = (uint32_t *)page;
    code[0] = 0xd2801168U; // mov x8, #139 (SYS_rt_sigreturn)
    code[1] = 0xd4000001U; // svc #0
}
