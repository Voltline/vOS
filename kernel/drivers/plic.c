// FILE: kernel/drivers/plic.c
// RISC-V PLIC: routes UART and VirtIO-net interrupts to every hart's S-mode context

#include "plic.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "smp.h"
#include "trap.h"
#include "tty.h"

#define PLIC_BASE              MMIO_VA(0x0c000000UL)
#define PLIC_REG(off)          (*(volatile uint32_t *)(PLIC_BASE + (off)))
#define PLIC_S_CONTEXT(hart)   ((hart) * 2 + 1)
#define PLIC_PRIORITY(irq)     PLIC_REG((irq) * 4UL)
#define PLIC_ENABLE(ctx)       PLIC_REG(0x2000UL + (ctx) * 0x80UL)
#define PLIC_THRESHOLD(ctx)    PLIC_REG(0x200000UL + (ctx) * 0x1000UL)
#define PLIC_CLAIM(ctx)        PLIC_REG(0x200004UL + (ctx) * 0x1000UL)

static uint32_t enabled_irqs = 0;

void plic_enable_irq(uint32_t irq)
{
    PLIC_PRIORITY(irq) = 1;
    enabled_irqs |= 1U << irq;
}

void plic_init_hart(uint64_t hartid)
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
    smp_cpu()->in_irq = true;
    while ((irq = PLIC_CLAIM(ctx)) != 0) {
        if (irq == PLIC_IRQ_UART0) {
            tty_handle_irq();
        } else {
            net_handle_irq();
        }
        PLIC_CLAIM(ctx) = irq;
    }
    smp_cpu()->in_irq = false;
}
