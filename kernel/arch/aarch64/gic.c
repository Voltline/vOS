// FILE: kernel/arch/aarch64/gic.c
// GICv3: the distributor routes device interrupts to the boot CPU, each CPU's redistributor
// takes its timer and IPIs, and the CPU interface is reached through ICC_* system registers.

#include "trap.h"
#include "kernel.h"
#include "smp.h"

#define GICD(off) (*(volatile uint32_t *)(MMIO_VA(PLAT_GICD_BASE) + (off)))
#define GICD_ROUTER(irq) (*(volatile uint64_t *)(MMIO_VA(PLAT_GICD_BASE) + 0x6000 + 8 * (irq)))
#define GICR(cpu, off) (*(volatile uint32_t *)(MMIO_VA(PLAT_GICR_BASE) + (cpu) * PLAT_GICR_STRIDE + (off)))
#define GICR_SGI(cpu, off) GICR(cpu, 0x10000 + (off))

#define GICD_CTLR       0x0000
#define GICD_IGROUPR    0x0080
#define GICD_ISENABLER  0x0100
#define GICD_ICENABLER  0x0180
#define GICD_IPRIORITYR 0x0400
#define GICD_CTLR_RWP   (1U << 31)
#define GICR_WAKER      0x0014
#define GICR_IGROUPR0   0x0080
#define GICR_ISENABLER0 0x0100
#define GICR_IPRIORITYR 0x0400

#define IRQ_PRIORITY 0xa0U

static bool dist_ready;
static uint64_t boot_mpidr_route;

static void dist_init(void)
{
    GICD(GICD_CTLR) = 0;
    while (GICD(GICD_CTLR) & GICD_CTLR_RWP) {
    }
    for (uint32_t i = 1; i < 32; i++) {
        GICD(GICD_IGROUPR + 4 * i) = 0xffffffffU; // SPIs are group 1 (IRQ at EL1)
    }
    // Affinity routing (ARE) with group 1 enabled; with one security state these are bits 4
    // and 1, which the non-secure view also uses for ARE_NS and EnableGrp1NS.
    GICD(GICD_CTLR) = (1U << 4) | (1U << 1);
    while (GICD(GICD_CTLR) & GICD_CTLR_RWP) {
    }
    uint64_t mpidr = READ_SYSREG(mpidr_el1);
    boot_mpidr_route = (mpidr & 0xffffffUL) | ((mpidr >> 32 & 0xff) << 32);
    dist_ready = true;
}

void arch_irq_enable_line(uint32_t irq)
{
    if (!dist_ready) {
        dist_init();
    }
    volatile uint8_t *prio = (volatile uint8_t *)(MMIO_VA(PLAT_GICD_BASE) + GICD_IPRIORITYR);
    prio[irq] = IRQ_PRIORITY;
    GICD_ROUTER(irq) = boot_mpidr_route;
    GICD(GICD_ISENABLER + 4 * (irq / 32)) = 1U << (irq % 32);
}

void arch_irq_disable_line(uint32_t irq)
{
    GICD(GICD_ICENABLER + 4 * (irq / 32)) = 1U << (irq % 32);
}

void arch_irq_init_cpu(uint64_t cpu)
{
    if (!dist_ready) {
        dist_init();
    }
    GICR(cpu, GICR_WAKER) &= ~(1U << 1); // ProcessorSleep
    while (GICR(cpu, GICR_WAKER) & (1U << 2)) { // ChildrenAsleep
    }
    GICR_SGI(cpu, GICR_IGROUPR0) = 0xffffffffU;
    for (uint32_t i = 0; i < 8; i++) {
        GICR_SGI(cpu, GICR_IPRIORITYR + 4 * i) = IRQ_PRIORITY * 0x01010101U;
    }
    GICR_SGI(cpu, GICR_ISENABLER0) = (1U << IRQ_IPI) | (1U << IRQ_VTIMER);

    WRITE_SYSREG(icc_sre_el1, READ_SYSREG(icc_sre_el1) | 1);
    arch_isb();
    WRITE_SYSREG(icc_pmr_el1, 0xff);
    WRITE_SYSREG(icc_bpr1_el1, 0);
    WRITE_SYSREG(icc_ctlr_el1, 0); // EOI both drops priority and deactivates
    WRITE_SYSREG(icc_igrpen1_el1, 1);
    arch_isb();
}

void arch_send_ipi(uint64_t cpu_mask)
{
    // CPUs 0..15 are Aff0 0..15 of cluster 0 on QEMU virt; the target list is Aff0 bits.
    if (cpu_mask & 0xffff) {
        __asm__ __volatile__("dsb ishst" ::: "memory");
        WRITE_SYSREG(icc_sgi1r_el1, ((uint64_t)IRQ_IPI << 24) | (cpu_mask & 0xffff));
        arch_isb();
    }
}

void gic_handle_irq(bool from_user)
{
    for (;;) {
        uint64_t irq = READ_SYSREG(icc_iar1_el1) & 0xffffff;
        if (irq >= 1020) {
            return; // Spurious: nothing (more) pending
        }
        // Drop the running priority first: the handler may switch to another thread.
        WRITE_SYSREG(icc_eoir1_el1, irq);
        arch_isb();
        if (irq == IRQ_VTIMER) {
            trap_timer(from_user);
            return; // trap_timer may have run other threads; take the rest on the next trap
        } else if (irq == IRQ_IPI) {
            // Sent to make this CPU re-check for runnable threads or pending signals, or to
            // request a memory barrier.
            smp_barrier_ack();
        } else {
            trap_device_irq((uint32_t)irq);
        }
    }
}
