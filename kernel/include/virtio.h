// FILE: kernel/include/virtio.h
// VirtIO-blk MMIO driver interface for QEMU virt (RV64 & AArch64)

#pragma once

#include "blk.h"
#include "common.h"

#define VIRTIO_BLK_SECTOR_SIZE 512UL

struct virtio_blk_stats {
    uint64_t requests;
    uint64_t read_sectors;
    uint64_t write_sectors;
    uint64_t irqs;
    uint64_t flushes;
    uint64_t queue_size;
    uint64_t max_inflight;
    uint32_t irq_mode;
    uint32_t has_flush;
};

// Probe QEMU virt MMIO slots and initialize virtio-blk.
// Returns true if a block device was found and initialized.
bool virtio_blk_init(void);

// Enable interrupt-driven completion after the platform interrupt controller is ready.
void virtio_blk_irq_ready(void);

// Returns total disk capacity in 512-byte sectors (0 if no disk attached).
uint64_t virtio_blk_capacity_sectors(void);

// Returns true if VIRTIO_BLK_F_FLUSH was negotiated.
bool virtio_blk_has_flush(void);

// Asynchronous submission and completion wait.
// `bio->done` is set to 1 (and `bio->cb` invoked outside lock) when finished.
int virtio_blk_submit(struct blk_bio *bio);
int virtio_blk_wait(struct blk_bio *bio);

// Flush device write cache (returns 0 if flush succeeded or device does not advertise FLUSH).
int virtio_blk_flush(void);

// Snapshot driver statistics.
void virtio_blk_get_stats(struct virtio_blk_stats *out);

// Synchronous 512-byte sector read/write. Returns 0 on success, negative on error.
int virtio_blk_read_sector(uint64_t sector, void *buf);
int virtio_blk_write_sector(uint64_t sector, const void *buf);

// Synchronous 4 KiB block read/write helpers (8 contiguous 512-byte sectors).
int virtio_blk_read_block(uint64_t block_no, void *buf);
int virtio_blk_write_block(uint64_t block_no, const void *buf);
