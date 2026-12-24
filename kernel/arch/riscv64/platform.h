// FILE: kernel/arch/riscv64/platform.h
// The QEMU RISC-V `virt` machine: where devices sit and which interrupts they raise

#pragma once

// The kernel owns RAM_BASE..MMIO_WINDOW + 1 GiB in every address space (see proc.h): RAM is
// identity-mapped from RAM_BASE up to RAM_MAX_END, and device registers sit in a 1 GiB window
// after it.
#define RAM_BASE        0x80000000UL
#define RAM_MAX_END     0x180000000UL // 4 GiB of RAM
#define MMIO_WINDOW     0x180000000UL
#define MMIO_VA(pa)     (MMIO_WINDOW + (pa))

// Below this, user programs and their heaps (brk) live
#define USER_BRK_LIMIT  RAM_BASE

#define PLAT_UART_BASE    0x10000000UL // NS16550A
#define PLAT_RTC_BASE     0x00101000UL // Goldfish RTC
#define PLAT_VIRTIO_BASE  0x10001000UL // 8 VirtIO-MMIO slots of 4 KiB
#define PLAT_VIRTIO_SLOTS 8
#define PLAT_VIRTIO_STRIDE 0x1000UL
#define PLAT_PLIC_BASE    0x0c000000UL
#define PLAT_PLIC_SIZE    0x00210000UL // Through the S-mode contexts of 4 harts

#define IRQ_VIRTIO0 1  // Slots 0..7 use IRQs 1..8
#define IRQ_UART0   10

// Device register ranges the kernel maps
#define PLAT_MMIO_REGIONS                                                     \
    {PLAT_UART_BASE, 9 * 4096UL}, /* UART and the VirtIO slots */             \
    {PLAT_RTC_BASE, 4096UL},                                                  \
    {PLAT_PLIC_BASE, PLAT_PLIC_SIZE}
