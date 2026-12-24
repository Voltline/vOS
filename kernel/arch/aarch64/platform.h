// FILE: kernel/arch/aarch64/platform.h
// The QEMU AArch64 `virt` machine (gic-version=3): where devices sit and which interrupts they raise

#pragma once

// The kernel owns RAM_BASE..MMIO_WINDOW + 1 GiB in every address space (see proc.h): RAM is
// identity-mapped from RAM_BASE up to RAM_MAX_END, and device registers sit in a 1 GiB window
// at MMIO_WINDOW.
#define RAM_BASE        0x40000000UL
#define RAM_MAX_END     0x140000000UL // 4 GiB of RAM
#define MMIO_WINDOW     0x180000000UL
#define MMIO_VA(pa)     (MMIO_WINDOW + (pa))

// Below this, user programs and their heaps (brk) live
#define USER_BRK_LIMIT  RAM_BASE

#define PLAT_GICD_BASE     0x08000000UL
#define PLAT_GICR_BASE     0x080a0000UL // One 128 KiB redistributor per CPU
#define PLAT_GICR_STRIDE   0x20000UL
#define PLAT_UART_BASE     0x09000000UL // PL011
#define PLAT_RTC_BASE      0x09010000UL // PL031
#define PLAT_VIRTIO_BASE   0x0a000000UL // 32 VirtIO-MMIO slots of 512 bytes
#define PLAT_VIRTIO_SLOTS  32
#define PLAT_VIRTIO_STRIDE 0x200UL

// GIC interrupt IDs: SGIs 0..15, PPIs 16..31, SPIs from 32
#define IRQ_IPI       0
#define IRQ_VTIMER    27
#define IRQ_UART0     33 // SPI 1
#define IRQ_VIRTIO0   48 // SPI 16; slots 0..31 use 48..79

// Device register ranges the kernel maps
#define PLAT_MMIO_REGIONS                                                     \
    {PLAT_GICD_BASE, 0x10000UL},                                              \
    {PLAT_GICR_BASE, 8 * PLAT_GICR_STRIDE},                                   \
    {PLAT_UART_BASE, 4096UL},                                                 \
    {PLAT_RTC_BASE, 4096UL},                                                  \
    {PLAT_VIRTIO_BASE, PLAT_VIRTIO_SLOTS * PLAT_VIRTIO_STRIDE}
