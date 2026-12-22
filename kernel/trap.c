// FILE: kernel/trap.c
// Supervisor-mode trap entry and handler (RV64)

#include "trap.h"
#include "kernel.h"

__attribute__((naked))
__attribute__((aligned(4)))
void kernel_entry(void)
{
    __asm__ __volatile__(
        "csrw sscratch, sp\n"
        "addi sp, sp, -8 * 32\n"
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

        "csrr a0, sscratch\n"
        "sd a0, 240(sp)\n"

        "mv a0, sp\n"
        "call handle_trap\n"

        "ld ra, 0(sp)\n"
        "ld gp, 8(sp)\n"
        "ld tp, 16(sp)\n"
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

void handle_trap(struct trap_frame *f)
{
    uint64_t scause = READ_CSR(scause);
    uint64_t stval = READ_CSR(stval);
    uint64_t sepc = READ_CSR(sepc);

    (void)f;
    PANIC("unexpected trap scause=%lx, stval=%lx, sepc=%lx", scause, stval, sepc);
}
