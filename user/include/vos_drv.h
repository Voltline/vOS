// FILE: user/include/vos_drv.h
// User-space drivers (docs/drivers.md): the requests of /dev/drv nodes. Mirrors
// kernel/include/udrv.h.

#pragma once

#include <stdint.h>
#include <sys/ioctl.h>

#define UDRV_BUS_VIRTIO_MMIO 1

struct udrv_info {
    uint32_t bus;
    uint32_t device_id;
    uint32_t vendor_id;
    uint32_t version;
    uint32_t slot;
    uint32_t irq;
    uint32_t reg_size;
    uint32_t page_size;
};

struct udrv_reg {
    uint32_t offset;
    uint32_t width;
    uint64_t value;
};

struct udrv_irq {
    int32_t port_fd;
    uint32_t id;
};

struct udrv_dma {
    uint64_t size;
    uint64_t phys;
    int32_t fd;
    uint32_t reserved;
};

#define UDRV_INFO  0x56440001UL
#define UDRV_READ  0x56440002UL
#define UDRV_WRITE 0x56440003UL
#define UDRV_IRQ   0x56440004UL
#define UDRV_DMA   0x56440005UL

static inline uint32_t udrv_read32(int fd, uint32_t offset)
{
    struct udrv_reg r = {offset, 4, 0};
    return ioctl(fd, UDRV_READ, &r) == 0 ? (uint32_t)r.value : 0xffffffffU;
}

static inline int udrv_write32(int fd, uint32_t offset, uint32_t value)
{
    struct udrv_reg r = {offset, 4, value};
    return ioctl(fd, UDRV_WRITE, &r);
}
