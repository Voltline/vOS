// FILE: kernel/arch/riscv64/signal.c
// Machine context of signal frames, the rt_sigreturn trampoline, and the handler's entry state

#include "kernel.h"
#include "proc.h"
#include "sigframe.h"
#include "syscall.h"

// trap_frame word index of x1..x31
static const uint8_t greg_index[32] = {
    [1] = 0, [2] = 30, [3] = 1, [4] = 2, [5] = 3, [6] = 4, [7] = 5, [8] = 18, [9] = 19,
    [10] = 10, [11] = 11, [12] = 12, [13] = 13, [14] = 14, [15] = 15, [16] = 16, [17] = 17,
    [18] = 20, [19] = 21, [20] = 22, [21] = 23, [22] = 24, [23] = 25, [24] = 26, [25] = 27,
    [26] = 28, [27] = 29, [28] = 6, [29] = 7, [30] = 8, [31] = 9,
};

void arch_sigframe_save(struct rt_sigframe *sf, const struct trap_frame *f)
{
    const uint64_t *regs = (const uint64_t *)(const void *)f;
    sf->uc.gregs[0] = f->sepc;
    for (int i = 1; i < 32; i++) {
        sf->uc.gregs[i] = regs[greg_index[i]];
    }
    arch_fp_save(sf->uc.fpregs);
}

void arch_sigframe_restore(struct trap_frame *f, const struct rt_sigframe *sf)
{
    uint64_t *regs = (uint64_t *)(void *)f;
    f->sepc = sf->uc.gregs[0] & ~1UL;
    for (int i = 1; i < 32; i++) {
        regs[greg_index[i]] = sf->uc.gregs[i];
    }
    arch_fp_restore(sf->uc.fpregs);
}

void arch_signal_enter(struct trap_frame *f, vaddr_t frame_va, vaddr_t handler, int sig)
{
    f->sp = frame_va;
    f->ra = USER_SIGTRAMP_VA;
    f->sepc = handler;
    f->a0 = (uint64_t)sig;
    f->a1 = frame_va + offsetof(struct rt_sigframe, info);
    f->a2 = frame_va + offsetof(struct rt_sigframe, uc);
}

void arch_sigtramp_code(void *page)
{
    uint32_t *code = (uint32_t *)page;
    code[0] = 0x08b00893U; // li a7, SYS_rt_sigreturn
    code[1] = 0x00000073U; // ecall
}
