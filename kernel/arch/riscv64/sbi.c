// FILE: kernel/arch/riscv64/sbi.c
// OpenSBI firmware calls: console, timer, IPIs, remote fences, hart start, and reset; and the
// goldfish RTC

#include "kernel.h"
#include "mm.h"

// OpenSBI extension IDs
#define SBI_EID_LEGACY_PUTCHAR 0x01L
#define SBI_EID_TIME           0x54494D45L // "TIME"
#define SBI_EID_HSM            0x48534DL   // "HSM"
#define SBI_FID_HSM_HART_START 0L
#define SBI_EID_IPI            0x735049L   // "sPI"
#define SBI_EID_RFENCE         0x52464E43L // "RFNC"
#define SBI_FID_REMOTE_FENCE_I    0L
#define SBI_FID_REMOTE_SFENCE_VMA 1L
#define SBI_EID_SRST           0x53525354L // "SRST"
#define SBI_SRST_SHUTDOWN      0L
#define SBI_SRST_COLD_REBOOT   1L

struct sbiret {
    long error;
    long value;
};

static struct sbiret sbi_call(long arg0, long arg1, long arg2, long arg3, long arg4, long arg5, long fid, long eid)
{
    register long a0 __asm__("a0") = arg0;
    register long a1 __asm__("a1") = arg1;
    register long a2 __asm__("a2") = arg2;
    register long a3 __asm__("a3") = arg3;
    register long a4 __asm__("a4") = arg4;
    register long a5 __asm__("a5") = arg5;
    register long a6 __asm__("a6") = fid;
    register long a7 __asm__("a7") = eid;

    __asm__ __volatile__(
        "ecall"
        : "=r"(a0), "=r"(a1)
        : "r"(a0), "r"(a1), "r"(a2), "r"(a3),
          "r"(a4), "r"(a5), "r"(a6), "r"(a7)
        : "memory"
    );
    return (struct sbiret){.error = a0, .value = a1};
}

void arch_console_putc(char ch)
{
    sbi_call((long)(unsigned char)ch, 0, 0, 0, 0, 0, 0, SBI_EID_LEGACY_PUTCHAR);
}

void arch_timer_set(uint64_t at)
{
    sbi_call((long)at, 0, 0, 0, 0, 0, 0, SBI_EID_TIME);
}

void arch_send_ipi(uint64_t cpu_mask)
{
    if (cpu_mask) {
        sbi_call((long)cpu_mask, 0, 0, 0, 0, 0, 0, SBI_EID_IPI);
    }
}

void arch_remote_tlb_flush(uint64_t cpu_mask)
{
    if (cpu_mask) {
        sbi_call((long)cpu_mask, 0, 0, -1, 0, 0, SBI_FID_REMOTE_SFENCE_VMA, SBI_EID_RFENCE);
    }
}

void arch_remote_tlb_flush_asid(uint64_t cpu_mask, uint16_t asid)
{
    if (cpu_mask) {
        if (asid == 0) {
            arch_remote_tlb_flush(cpu_mask);
        } else {
            sbi_call((long)cpu_mask, 0, 0, -1, (long)asid, 0, 2, SBI_EID_RFENCE);
        }
    }
}

void arch_remote_icache_sync(uint64_t cpu_mask)
{
    if (cpu_mask) {
        sbi_call((long)cpu_mask, 0, 0, 0, 0, 0, SBI_FID_REMOTE_FENCE_I, SBI_EID_RFENCE);
    }
}

__attribute__((naked))
static void secondary_boot(void)
{
    // OpenSBI HSM enters with a0 = hartid, a1 = opaque (top of secondary stack).
    __asm__ __volatile__(
        "mv tp, a0\n"
        "mv sp, a1\n"
        "j secondary_main\n"
    );
}

bool arch_start_cpu(uint64_t cpu, uintptr_t stack_top)
{
    return sbi_call((long)cpu, (long)(uintptr_t)secondary_boot, (long)stack_top, 0, 0, 0,
                    SBI_FID_HSM_HART_START, SBI_EID_HSM).error == 0;
}

void arch_system_reset(bool reboot)
{
    sbi_call(reboot ? SBI_SRST_COLD_REBOOT : SBI_SRST_SHUTDOWN, 0, 0, 0, 0, 0, 0, SBI_EID_SRST);
    PANIC("system_reset: not supported by the firmware");
}

uint64_t arch_rtc_ns(void)
{
    // Goldfish RTC: reading the low word latches the high word.
    volatile uint32_t *rtc = (volatile uint32_t *)MMIO_VA(PLAT_RTC_BASE);
    uint64_t lo = rtc[0];
    uint64_t hi = rtc[1];
    return (hi << 32) | lo;
}
