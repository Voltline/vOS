// FILE: kernel/arch/riscv64/cpu.c
// Kernel context switch, lazy FP state, and the boot entry point

#include "kernel.h"
#include "mm.h"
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

// ===== RVV (RISC-V Vector 1.0) lazy context save/restore =====

struct rvv_state {
    uint64_t vstart; // offset 0
    uint64_t vcsr;   // offset 8
    uint64_t vl;     // offset 16
    uint64_t vtype;  // offset 24
    uint64_t vlenb;  // offset 32
    uint64_t pad;    // offset 40
    uint8_t vregs[]; // offset 48: 32 * vlenb bytes
} __attribute__((aligned(16)));

static size_t rvv_vlenb;

void arch_vec_init(void)
{
    if (rvv_vlenb != 0) {
        return;
    }
    uint64_t prev = READ_CSR(sstatus);
    WRITE_CSR(sstatus, (prev & ~SSTATUS_VS_MASK) | SSTATUS_VS_INITIAL);
    uint64_t probe = READ_CSR(sstatus);
    if ((probe & SSTATUS_VS_MASK) != 0) {
        uint64_t vlenb = 0;
        __asm__ __volatile__("csrr %0, 0xc22" : "=r"(vlenb));
        if (vlenb >= 16 && vlenb <= 1024 && (vlenb & (vlenb - 1)) == 0) {
            rvv_vlenb = (size_t)vlenb;
        }
    }
    WRITE_CSR(sstatus, prev & ~SSTATUS_VS_MASK);
    // Announce it once, from whichever hart probes first (the boot hart need not be hart 0)
    static int announced;
    if (rvv_vlenb != 0 && __atomic_exchange_n(&announced, 1, __ATOMIC_RELAXED) == 0) {
        printf("[INIT] RVV enabled: VLEN=%lu bits (vlenb=%lu)\n",
               (unsigned long)(rvv_vlenb * 8), (unsigned long)rvv_vlenb);
    }
}

uint64_t arch_hwcap(void)
{
    uint64_t hwcap = 0x112dUL; // I, M, A, F, D, C
    if (rvv_vlenb != 0) {
        hwcap |= 1UL << 21; // V ('V' - 'A')
    }
    return hwcap;
}

void *arch_vec_alloc(void)
{
    if (rvv_vlenb == 0) {
        return NULL;
    }
    size_t sz = sizeof(struct rvv_state) + 32 * rvv_vlenb;
    struct rvv_state *s = (struct rvv_state *)kmalloc(sz);
    if (!s) {
        return NULL;
    }
    memset(s, 0, sz);
    s->vlenb = rvv_vlenb;
    return s;
}

size_t arch_sve_vl(void)
{
    return 0;
}

void arch_vec_free(void *vec)
{
    kfree(vec);
}

void arch_vec_save(void *vec)
{
    if (!vec || rvv_vlenb == 0) {
        return;
    }
    struct rvv_state *s = (struct rvv_state *)vec;
    uint64_t prev = READ_CSR(sstatus);
    WRITE_CSR(sstatus, (prev & ~SSTATUS_VS_MASK) | SSTATUS_VS_INITIAL);
    uint64_t vlenb = rvv_vlenb;
    uint8_t *base = s->vregs;
    __asm__ __volatile__(
        ".option push\n"
        ".option arch, +v\n"
        "csrr t0, vstart\n"
        "sd t0, 0(%0)\n"
        "csrr t0, vcsr\n"
        "sd t0, 8(%0)\n"
        "csrr t0, vl\n"
        "sd t0, 16(%0)\n"
        "csrr t0, vtype\n"
        "sd t0, 24(%0)\n"
        "sd %2, 32(%0)\n"
        "csrwi vstart, 0\n"
        "slli t1, %2, 3\n"
        "mv t2, %1\n"
        "vs8r.v v0, (t2)\n"
        "add t2, t2, t1\n"
        "vs8r.v v8, (t2)\n"
        "add t2, t2, t1\n"
        "vs8r.v v16, (t2)\n"
        "add t2, t2, t1\n"
        "vs8r.v v24, (t2)\n"
        ".option pop\n"
        :
        : "r"(s), "r"(base), "r"(vlenb)
        : "t0", "t1", "t2", "memory");
    WRITE_CSR(sstatus, prev & ~SSTATUS_VS_MASK);
}

void arch_vec_restore(const void *vec)
{
    if (!vec || rvv_vlenb == 0) {
        return;
    }
    const struct rvv_state *s = (const struct rvv_state *)vec;
    uint64_t prev = READ_CSR(sstatus);
    WRITE_CSR(sstatus, (prev & ~SSTATUS_VS_MASK) | SSTATUS_VS_INITIAL);
    uint64_t vlenb = s->vlenb ? s->vlenb : rvv_vlenb;
    const uint8_t *base = s->vregs;
    __asm__ __volatile__(
        ".option push\n"
        ".option arch, +v\n"
        "csrwi vstart, 0\n"
        "slli t1, %2, 3\n"
        "mv t2, %1\n"
        "vl8r.v v0, (t2)\n"
        "add t2, t2, t1\n"
        "vl8r.v v8, (t2)\n"
        "add t2, t2, t1\n"
        "vl8r.v v16, (t2)\n"
        "add t2, t2, t1\n"
        "vl8r.v v24, (t2)\n"
        "ld t0, 16(%0)\n"
        "ld t1, 24(%0)\n"
        "vsetvl t2, t0, t1\n"
        "ld t0, 8(%0)\n"
        "csrw vcsr, t0\n"
        "ld t0, 0(%0)\n"
        "csrw vstart, t0\n"
        ".option pop\n"
        :
        : "r"(s), "r"(base), "r"(vlenb)
        : "t0", "t1", "t2", "memory");
    WRITE_CSR(sstatus, (prev & ~SSTATUS_VS_MASK) | SSTATUS_VS_INITIAL);
}

static bool is_rvv_insn(uint32_t insn)
{
    uint32_t op = insn & 0x7fU;
    if (op == 0x57U) { // OP-V
        return true;
    }
    if (op == 0x07U || op == 0x27U) { // LOAD-FP / STORE-FP vector widths
        uint32_t f3 = (insn >> 12) & 0x7U;
        return f3 == 0U || f3 == 5U || f3 == 6U || f3 == 7U;
    }
    if (op == 0x73U) { // SYSTEM: CSR instructions touching vector CSRs
        uint32_t f3 = (insn >> 12) & 0x7U;
        if (f3 != 0U) {
            uint32_t csr = (insn >> 20) & 0xfffU;
            return csr == 0x008U || csr == 0x009U || csr == 0x00aU || csr == 0x00fU ||
                   csr == 0xc20U || csr == 0xc21U || csr == 0xc22U;
        }
    }
    return false;
}

bool arch_vec_handle_trap(struct process *p, struct trap_frame *f, uint64_t stval)
{
    if (rvv_vlenb == 0 || !p || (f->sstatus & SSTATUS_VS_MASK) != 0) {
        return false;
    }
    uint32_t insn = (uint32_t)stval;
    if (insn == 0 && !copy_from_user(p->root_pt, &insn, f->sepc, sizeof(insn))) {
        return false;
    }
    if (!is_rvv_insn(insn)) {
        return false;
    }
    if (!p->vec) {
        p->vec = arch_vec_alloc();
        if (!p->vec) {
            return false;
        }
    }
    arch_vec_restore(p->vec);
    f->sstatus = (f->sstatus & ~SSTATUS_VS_MASK) | SSTATUS_VS_INITIAL;
    return true;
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
