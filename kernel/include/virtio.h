// FILE: kernel/include/virtio.h
// VirtIO-blk MMIO driver interface for QEMU virt (RV64)

#pragma once

#include "common.h"

#define VIRTIO_BLK_SECTOR_SIZE 512UL

// Probe QEMU virt MMIO slots (0x10001000..0x10008000) and initialize virtio-blk.
// Returns true if a block device was found and initialized.
bool virtio_blk_init(void);

// Returns total disk capacity in 512-byte sectors (0 if no disk attached).
uint64_t virtio_blk_capacity_sectors(void);

// Synchronous 512-byte sector read/write. Returns 0 on success, negative on error.
int virtio_blk_read_sector(uint64_t sector, void *buf);
int virtio_blk_write_sector(uint64_t sector, const void *buf);

// Synchronous 4 KiB block read/write helpers (8 contiguous 512-byte sectors).
int virtio_blk_read_block(uint64_t block_no, void *buf);
int virtio_blk_write_block(uint64_t block_no, const void *buf);
