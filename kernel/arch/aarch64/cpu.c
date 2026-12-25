// FILE: kernel/arch/aarch64/cpu.c
// Boot (the Linux arm64 Image header, the early MMU), CPU setup, context switch, and FP state

#include "kernel.h"
#include "proc.h"

// MAIR_EL1: attribute 0 is normal write-back memory, attribute 1 device nGnRE.
#define MAIR_VALUE 0x04ffUL
// TCR_EL1: T0SZ = 25 (39-bit addresses), write-back walks, inner shareable, 4 KiB granule,
// TTBR1 walks disabled (EPD1). IPS is filled in from ID_AA64MMFR0_EL1.
#define TCR_VALUE ((25UL << 0) | (1UL << 8) | (1UL << 10) | (3UL << 12) | (1UL << 23))
// SCTLR_EL1: MMU, caches, SP alignment checks, EL0 cache maintenance (UCI, UCT, DZE), no
// WFI/WFE traps, and the RES1 bits of ARMv8.0.
#define SCTLR_VALUE                                                                         \
    ((1UL << 0) | (1UL << 2) | (1UL << 3) | (1UL << 4) | (1UL << 11) | (1UL << 12) |       \
     (1UL << 14) | (1UL << 15) | (1UL << 16) | (1UL << 18) | (1UL << 20) | (1UL << 22) |   \
     (1UL << 23) | (1UL << 26) | (1UL << 28) | (1UL << 29))

#define TCR_ASM   "0x803519"   // TCR_VALUE, for the assembler
#define SCTLR_ASM "0x34d5d81d" // SCTLR_VALUE
_Static_assert(TCR_VALUE == 0x803519 && SCTLR_VALUE == 0x34d5d81d, "TCR_ASM, SCTLR_ASM");

#define BLOCK_RAM ((1UL << 0) | (1UL << 10) | (3UL << 8) | (1UL << 54))
#define BLOCK_DEV ((1UL << 0) | (1UL << 10) | (1UL << 2) | (1UL << 53) | (1UL << 54))
#define GIB       (1UL << 30)

// Until vmm_init() builds the real tables: RAM identity-mapped, devices in the MMIO window,
// as 1 GiB blocks.
__attribute__((aligned(4096), used))
static const uint64_t boot_l1[512] = {
    [RAM_BASE / GIB + 0] = RAM_BASE + 0 * GIB + BLOCK_RAM,
    [RAM_BASE / GIB + 1] = RAM_BASE + 1 * GIB + BLOCK_RAM,
    [RAM_BASE / GIB + 2] = RAM_BASE + 2 * GIB + BLOCK_RAM,
    [RAM_BASE / GIB + 3] = RAM_BASE + 3 * GIB + BLOCK_RAM,
    [MMIO_WINDOW / GIB] = 0 + BLOCK_DEV,
};
_Static_assert(RAM_MAX_END - RAM_BASE == 4 * GIB, "boot_l1 maps 4 GiB of RAM");

uint64_t arch_timebase_hz, arch_tick_interval, arch_ns_mult, arch_tick_mult;
static uint64_t dcache_line = 64;

void kernel_main(uint64_t boot_cpu, const uint8_t *dtb);

// The Image header (Documentation/arch/arm64/booting.rst), then the entry of the boot CPU.
// QEMU enters at EL1 with the MMU off and x0 = the device tree.
__attribute__((section(".text.boot"), naked, used))
void _head(void)
{
    __asm__ __volatile__(
        "b primary_entry\n"
        ".long 0\n"
        ".quad 0x200000\n"      // text_offset
        ".quad __image_size\n"
        ".quad 0x2\n"           // Little-endian, 4 KiB pages
        ".quad 0, 0, 0\n"
        ".ascii \"ARM\\x64\"\n"
        ".long 0\n"

        "primary_entry:\n"
        "mov x19, x0\n"
        "bl early_cpu_setup\n"
        "adrp x0, __stack_top\n"
        "add x0, x0, :lo12:__stack_top\n"
        "mov sp, x0\n"
        "bl mpidr_cpu\n"
        "mov x1, x19\n"
        "b kernel_main\n"

        // PSCI CPU_ON enters here with the MMU off and x0 = the stack top.
        ".global secondary_entry\n"
        "secondary_entry:\n"
        "mov x19, x0\n"
        "bl early_cpu_setup\n"
        "mov sp, x19\n"
        "bl mpidr_cpu\n"
        "b secondary_main\n"

        // Turn on the MMU with boot_l1, FP/SIMD for EL0, and the counter for EL0.
        // Uses only x0..x3 and no stack.
        "early_cpu_setup:\n"
        "mov x0, #(3 << 20)\n"
        "msr cpacr_el1, x0\n"   // FPEN: no FP/SIMD traps
        "mov x0, #2\n"
        "msr cntkctl_el1, x0\n" // EL0VCTEN: EL0 may read the virtual counter
        "msr oslar_el1, xzr\n"  // Unlock the OS lock, for single step
        "msr mdscr_el1, xzr\n"
        "mov x0, #0x04ff\n"
        "msr mair_el1, x0\n"
        "mrs x1, id_aa64mmfr0_el1\n"
        "and x1, x1, #7\n"
        "cmp x1, #5\n"
        "mov x2, #5\n"
        "csel x1, x1, x2, ls\n"
        "ldr x0, =" TCR_ASM "\n"
        "orr x0, x0, x1, lsl #32\n" // IPS
        "msr tcr_el1, x0\n"
        "adrp x0, boot_l1\n"
        "msr ttbr0_el1, x0\n"
        "isb\n"
        "tlbi vmalle1\n"
        "dsb nsh\n"
        "ldr x0, =" SCTLR_ASM "\n"
        "msr sctlr_el1, x0\n"
        "isb\n"
        "ret\n"

        // x0 = this CPU's index: Aff0 + 16 * Aff1, as QEMU virt numbers them with GICv3
        "mpidr_cpu:\n"
        "mrs x1, mpidr_el1\n"
        "and x0, x1, #0xff\n"
        "ubfx x1, x1, #8, #8\n"
        "add x0, x0, x1, lsl #4\n"
        "msr tpidr_el1, x0\n"
        "ret\n"
        ".ltorg\n"
    );
}

// Called once on the boot CPU, from arch_trap_init(), before anything reads the time.
static void time_init(void)
{
    arch_timebase_hz = READ_SYSREG(cntfrq_el0);
    if (arch_timebase_hz == 0) {
        arch_timebase_hz = 62500000; // QEMU's default
    }
    arch_tick_interval = arch_timebase_hz / 100;
    arch_ns_mult = (1000000000UL << 32) / arch_timebase_hz;
    arch_tick_mult = (arch_timebase_hz << 32) / 1000000000UL;
    dcache_line = 4UL << ((READ_SYSREG(ctr_el0) >> 16) & 0xf);
}

void arch_cpu_init(void)
{
    if (arch_timebase_hz == 0) {
        time_init();
    }
}

void arch_code_written(paddr_t pa, size_t len)
{
    uintptr_t end = (uintptr_t)pa + len;
    for (uintptr_t a = (uintptr_t)pa & ~(dcache_line - 1); a < end; a += dcache_line) {
        __asm__ __volatile__("dc cvau, %0" ::"r"(a) : "memory");
    }
    __asm__ __volatile__("dsb ish" ::: "memory");
}

uint64_t arch_hwcap(void)
{
    uint64_t hwcap = (1UL << 0) | (1UL << 1); // FP, ASIMD
    uint64_t isar0 = READ_SYSREG(id_aa64isar0_el1);
    if (((isar0 >> 4) & 0xf) >= 1) {
        hwcap |= 1UL << 3; // AES
    }
    if (((isar0 >> 4) & 0xf) >= 2) {
        hwcap |= 1UL << 4; // PMULL
    }
    if (((isar0 >> 8) & 0xf) >= 1) {
        hwcap |= 1UL << 5; // SHA1
    }
    if (((isar0 >> 12) & 0xf) >= 1) {
        hwcap |= 1UL << 6; // SHA2
    }
    if (((isar0 >> 16) & 0xf) >= 1) {
        hwcap |= 1UL << 7; // CRC32
    }
    if (((isar0 >> 20) & 0xf) >= 2) {
        hwcap |= 1UL << 8; // ATOMICS (LSE)
    }
    return hwcap;
}

__attribute__((naked))
void arch_switch_context(struct cpu_context *prev, struct cpu_context *next)
{
    __asm__ __volatile__(
        "stp x19, x20, [x0, #0]\n"
        "stp x21, x22, [x0, #16]\n"
        "stp x23, x24, [x0, #32]\n"
        "stp x25, x26, [x0, #48]\n"
        "stp x27, x28, [x0, #64]\n"
        "stp x29, x30, [x0, #80]\n"
        "mov x9, sp\n"
        "str x9, [x0, #96]\n"

        "ldp x19, x20, [x1, #0]\n"
        "ldp x21, x22, [x1, #16]\n"
        "ldp x23, x24, [x1, #32]\n"
        "ldp x25, x26, [x1, #48]\n"
        "ldp x27, x28, [x1, #64]\n"
        "ldp x29, x30, [x1, #80]\n"
        "ldr x9, [x1, #96]\n"
        "mov sp, x9\n"
        "ret\n"
    );
}

// The kernel is built with -mgeneral-regs-only, so user FP/SIMD registers stay live across
// traps and only need saving when switching threads or building signal frames.
#define FP_PAIRS(op)                                                                    \
    op(0, 1, 0) op(2, 3, 32) op(4, 5, 64) op(6, 7, 96) op(8, 9, 128) op(10, 11, 160)   \
    op(12, 13, 192) op(14, 15, 224) op(16, 17, 256) op(18, 19, 288) op(20, 21, 320)    \
    op(22, 23, 352) op(24, 25, 384) op(26, 27, 416) op(28, 29, 448) op(30, 31, 480)
#define FP_STORE(a, b, off) "stp q" #a ", q" #b ", [x0, #" #off "]\n"
#define FP_LOAD(a, b, off)  "ldp q" #a ", q" #b ", [x0, #" #off "]\n"

__attribute__((naked))
void arch_fp_save(uint64_t *fp)
{
    __asm__ __volatile__(
        ".arch_extension fp\n"
        ".arch_extension simd\n"
        FP_PAIRS(FP_STORE)
        "mrs x1, fpsr\n"
        "mrs x2, fpcr\n"
        "add x3, x0, #512\n"
        "stp w1, w2, [x3]\n"
        "str xzr, [x3, #8]\n"
        "ret\n"
    );
}

__attribute__((naked))
void arch_fp_restore(const uint64_t *fp)
{
    __asm__ __volatile__(
        ".arch_extension fp\n"
        ".arch_extension simd\n"
        FP_PAIRS(FP_LOAD)
        "add x3, x0, #512\n"
        "ldp w1, w2, [x3]\n"
        "msr fpsr, x1\n"
        "msr fpcr, x2\n"
        "ret\n"
    );
}

// AArch64 NEON (q0..q31, fpsr, fpcr) is saved and restored in arch_fp_save/arch_fp_restore.
void arch_vec_init(void) {}
void *arch_vec_alloc(void) { return NULL; }
void arch_vec_free(void *vec) { (void)vec; }
void arch_vec_save(void *vec) { (void)vec; }
void arch_vec_restore(const void *vec) { (void)vec; }
