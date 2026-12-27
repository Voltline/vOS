// FILE: kernel/arch/riscv64/plic.c
// RISC-V PLIC: routes UART and VirtIO-net interrupts to every hart's S-mode context

#include "plic.h"
#include "kernel.h"
#include "smp.h"
#include "trap.h"

#define PLIC_BASE              MMIO_VA(PLAT_PLIC_BASE)
#define PLIC_REG(off)          (*(volatile uint32_t *)(PLIC_BASE + (off)))
#define PLIC_S_CONTEXT(hart)   ((hart) * 2 + 1)
#define PLIC_PRIORITY(irq)     PLIC_REG((irq) * 4UL)
#define PLIC_ENABLE(ctx)       PLIC_REG(0x2000UL + (ctx) * 0x80UL)
#define PLIC_THRESHOLD(ctx)    PLIC_REG(0x200000UL + (ctx) * 0x1000UL)
#define PLIC_CLAIM(ctx)        PLIC_REG(0x200004UL + (ctx) * 0x1000UL)

// Every hart enables the VirtIO slots' lines from the start, with priority 0 (masked) until a
// driver enables one: a priority is one register for all harts, so lines go on and off any time.
static uint32_t enabled_irqs = ((1U << PLAT_VIRTIO_SLOTS) - 1U) << IRQ_VIRTIO0;

void arch_irq_enable_line(uint32_t irq)
{
    PLIC_PRIORITY(irq) = 1;
    enabled_irqs |= 1U << irq;
}

void arch_irq_disable_line(uint32_t irq)
{
    PLIC_PRIORITY(irq) = 0;
}

void arch_irq_init_cpu(uint64_t hartid)
{
    uint64_t ctx = PLIC_S_CONTEXT(hartid);
    PLIC_ENABLE(ctx) = enabled_irqs;
    PLIC_THRESHOLD(ctx) = 0;
    WRITE_CSR(sie, READ_CSR(sie) | SIE_SEIE | SIE_SSIE);
}

void plic_handle_irq(void)
{
    uint64_t ctx = PLIC_S_CONTEXT(smp_hartid());
    uint32_t irq;
    while ((irq = PLIC_CLAIM(ctx)) != 0) {
        trap_device_irq(irq);
        PLIC_CLAIM(ctx) = irq;
    }
}
