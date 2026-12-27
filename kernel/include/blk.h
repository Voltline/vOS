// FILE: kernel/include/blk.h
// Block I/O layer interface: scatter-gather bios, request merging, and sequential read-ahead

#pragma once

#include "common.h"

#define BLK_SECTOR_SIZE 512UL
#define BLK_BLOCK_SIZE  4096UL
#define BLK_MAX_SEGS    16U

#define BLK_BIO_WRITE   (1U << 0)
#define BLK_BIO_FLUSH   (1U << 1)
#define BLK_BIO_NOWAIT  (1U << 2) // Return -EAGAIN instead of waiting if queue is full

struct blk_seg {
    void *buf;     // Kernel virtual address (translated per page for DMA)
    uint32_t len;  // Byte length (multiple of BLK_SECTOR_SIZE, must not cross a page boundary)
};

struct blk_bio {
    uint64_t sector;
    uint32_t nr_segs;
    uint32_t flags;
    struct blk_seg segs[BLK_MAX_SEGS];
    void (*cb)(struct blk_bio *bio, void *arg);
    void *cb_arg;
    volatile int done;
    int error;
};

void blk_init(void);

// Synchronous 4 KiB block read/write (checks/populates read-ahead cache on reads,
// invalidates overlapping read-ahead slots on writes).
int blk_read_block(uint64_t block_no, void *buf);
int blk_write_block(uint64_t block_no, const void *buf);

// Multi-block scatter-gather read/write: `bufs[i]` is a BLK_BLOCK_SIZE buffer for block `start + i`.
// Merges adjacent blocks into scatter-gather bios up to BLK_MAX_SEGS blocks per request.
int blk_read_blocks(uint64_t start_block, void **bufs, uint32_t count);
int blk_write_blocks(uint64_t start_block, const void **bufs, uint32_t count);

// Contiguous multi-block read/write into/from a single virtually contiguous buffer.
int blk_read_contig(uint64_t start_block, void *buf, uint32_t count);
int blk_write_contig(uint64_t start_block, const void *buf, uint32_t count);

// Issue a durable cache flush to the underlying block device (no-op if device lacks FLUSH).
int blk_flush(void);

// Background-class I/O throttling (docs/qos.md): blk_note_io() is called for each request a
// thread submits; blk_throttle() on the way back to user space, with no locks held, makes a
// background-class thread that did I/O wait while other threads' I/O is still going on.
void blk_note_io(void);
void blk_throttle(void);

// Format /proc/vos/blk status text.
size_t blk_proc_status(char *buf, size_t max);
