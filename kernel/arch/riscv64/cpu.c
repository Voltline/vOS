// FILE: kernel/arch/riscv64/cpu.c
// Kernel context switch, lazy FP state, and the boot entry point

#include "kernel.h"
#include "proc.h"

__attribute__((naked))
void arch_switch_context(struct cpu_context *prev, struct cpu_context *next)
{
    __asm__ __volatile__(
        "sd ra,  0(a0)\n"
        "sd sp,  8(a0)\n"
        "sd s0,  16(a0)\n"
        "sd s1,  24(a0)\n"
        "sd s2,  32(a0)\n"
        "sd s3,  40(a0)\n"
        "sd s4,  48(a0)\n"
        "sd s5,  56(a0)\n"
        "sd s6,  64(a0)\n"
        "sd s7,  72(a0)\n"
        "sd s8,  80(a0)\n"
        "sd s9,  88(a0)\n"
        "sd s10, 96(a0)\n"
        "sd s11, 104(a0)\n"

        "ld ra,  0(a1)\n"
        "ld sp,  8(a1)\n"
        "ld s0,  16(a1)\n"
        "ld s1,  24(a1)\n"
        "ld s2,  32(a1)\n"
        "ld s3,  40(a1)\n"
        "ld s4,  48(a1)\n"
        "ld s5,  56(a1)\n"
        "ld s6,  64(a1)\n"
        "ld s7,  72(a1)\n"
        "ld s8,  80(a1)\n"
        "ld s9,  88(a1)\n"
        "ld s10, 96(a1)\n"
        "ld s11, 104(a1)\n"
        "ret\n"
    );
}

// The kernel itself is built without FP instructions, so user FP registers stay live across
// traps and only need saving when switching processes or building signal frames.
#define FP_ALL(op)                                                                       \
    op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) op(8) op(9) op(10) op(11) op(12)      \
    op(13) op(14) op(15) op(16) op(17) op(18) op(19) op(20) op(21) op(22) op(23) op(24)   \
    op(25) op(26) op(27) op(28) op(29) op(30) op(31)
#define FP_STORE(n) "fsd f" #n ", " #n "*8(a0)\n"
#define FP_LOAD(n)  "fld f" #n ", " #n "*8(a0)\n"

__attribute__((naked))
void arch_fp_save(uint64_t *fp)
{
    __asm__ __volatile__(
        ".option push\n"
        ".option arch, +f, +d\n"
        "li t0, 0x6000\n"
        "csrs sstatus, t0\n"
        FP_ALL(FP_STORE)
        "frcsr t0\n"
        "sd t0, 256(a0)\n"
        "ret\n"
        ".option pop\n"
    );
}

__attribute__((naked))
void arch_fp_restore(const uint64_t *fp)
{
    __asm__ __volatile__(
        ".option push\n"
        ".option arch, +f, +d\n"
        "li t0, 0x6000\n"
        "csrs sstatus, t0\n"
        FP_ALL(FP_LOAD)
        "ld t0, 256(a0)\n"
        "fscsr t0\n"
        "ret\n"
        ".option pop\n"
    );
}

void kernel_main(uint64_t boot_cpu, const uint8_t *dtb);

__attribute__((section(".text.boot")))
__attribute__((naked))
void boot(void)
{
    // OpenSBI enters with a0 = hartid, a1 = dtb. Keep both for kernel_main().
    __asm__ __volatile__(
        "mv tp, a0\n"
        "la sp, __stack_top\n"
        "j kernel_main\n"
    );
}
