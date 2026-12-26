// FILE: kernel/arch/aarch64/platform.c
// PSCI (CPU start, power off, reset), the PL031 RTC, the console, and remote cache and TLB
// maintenance on QEMU virt

#include "kernel.h"
#include "tty.h"

#define PSCI_CPU_ON       0xc4000003UL
#define PSCI_SYSTEM_OFF   0x84000008UL
#define PSCI_SYSTEM_RESET 0x84000009UL

// QEMU virt's device tree says PSCI is called with hvc.
static long psci_call(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    __asm__ __volatile__("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory");
    return (long)x0;
}

void secondary_entry(void);

bool arch_start_cpu(uint64_t cpu, uintptr_t stack_top)
{
    if (cpu >= 16) {
        return false;
    }
    // The new CPU starts with its MMU off: make what it reads before turning it on visible in
    // memory. It reads only the boot page table and code, which are part of the loaded image.
    __asm__ __volatile__("dsb sy" ::: "memory");
    return psci_call(PSCI_CPU_ON, cpu, (uint64_t)(uintptr_t)secondary_entry, stack_top) == 0;
}

__attribute__((noreturn)) void arch_system_reset(bool reboot)
{
    psci_call(reboot ? PSCI_SYSTEM_RESET : PSCI_SYSTEM_OFF, 0, 0, 0);
    for (;;) {
        arch_wait_for_interrupt();
    }
}

uint64_t arch_rtc_ns(void)
{
    volatile uint32_t *rtc = (volatile uint32_t *)MMIO_VA(PLAT_RTC_BASE);
    return (uint64_t)rtc[0] * 1000000000UL; // RTCDR: seconds since the epoch
}

void arch_console_putc(char ch)
{
    uart_putc(ch);
}

// TLB invalidation and instruction cache invalidation are broadcast in the inner-shareable
// domain, so no other CPU needs to be interrupted.
void arch_remote_tlb_flush(uint64_t cpu_mask)
{
    if (cpu_mask) {
        __asm__ __volatile__("dsb ishst\n\ttlbi vmalle1is\n\tdsb ish\n\tisb" ::: "memory");
    }
}

void arch_remote_tlb_flush_asid(uint64_t cpu_mask, uint16_t asid)
{
    if (cpu_mask) {
        if (asid == 0) {
            arch_remote_tlb_flush(cpu_mask);
        } else {
            uint64_t arg = (uint64_t)asid << TTBR_ASID_SHIFT;
            __asm__ __volatile__("dsb ishst\n\ttlbi aside1is, %0\n\tdsb ish\n\tisb" ::"r"(arg) : "memory");
        }
    }
}

void arch_remote_icache_sync(uint64_t cpu_mask)
{
    (void)cpu_mask; // arch_icache_sync_local() already used ic ialluis
}
