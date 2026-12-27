// FILE: kernel/include/udrv.h
// User-space drivers (docs/drivers.md): the /dev/drv nodes and their requests. user/include/vos_drv.h
// repeats the requests for programs.

#pragma once

#include "common.h"

#define UDRV_BUS_VIRTIO_MMIO 1

struct udrv_info {
    uint32_t bus;       // UDRV_BUS_*
    uint32_t device_id; // VirtIO device type (4: entropy)
    uint32_t vendor_id;
    uint32_t version;   // Of the MMIO transport: 1 legacy, 2 modern
    uint32_t slot;
    uint32_t irq;
    uint32_t reg_size;  // Bytes of registers UDRV_READ and UDRV_WRITE reach
    uint32_t page_size;
};

struct udrv_reg {
    uint32_t offset; // From the device's first register; a multiple of width
    uint32_t width;  // 1, 2, or 4 bytes
    uint64_t value;
};

struct udrv_irq {
    int32_t port_fd; // A send right: each interrupt posts message `id` there; -1 stops them
    uint32_t id;
};

struct udrv_dma {
    uint64_t size; // In: bytes, rounded up to pages
    uint64_t phys; // Out: the bus address of the first byte; the pages are contiguous
    int32_t fd;    // Out: mmap() it MAP_SHARED to reach the memory
    uint32_t reserved;
};

#define UDRV_INFO  0x56440001UL // 'V' 'D' 1
#define UDRV_READ  0x56440002UL
#define UDRV_WRITE 0x56440003UL
#define UDRV_IRQ   0x56440004UL
#define UDRV_DMA   0x56440005UL

struct vnode_ops;
int udrv_count(void);          // Devices for user-space drivers, found on the first call
const char *udrv_name(int i);  // virtio-rng0, ...
const struct vnode_ops *udrv_ops(void);
