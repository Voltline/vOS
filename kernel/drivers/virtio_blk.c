// FILE: kernel/drivers/virtio_blk.c
// Async interrupt-driven VirtIO-blk MMIO driver (legacy v1 and modern v2)

#include "virtio.h"
#include "virtio_mmio.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "trace.h"

#define VIRTIO_DEV_BLK      2U
#define VIRTIO_BLK_F_FLUSH  (1U << 9)

#define VIRTIO_BLK_T_IN     0U
#define VIRTIO_BLK_T_OUT    1U
#define VIRTIO_BLK_T_FLUSH  4U

#define BLK_QUEUE_SIZE      128U
#define BLK_MAX_SLOTS       32U
#define BLK_MAX_DATA_DESCS  (BLK_MAX_SEGS * 2U)
#define BLK_MAX_REQ_DESCS   (BLK_MAX_DATA_DESCS + 2U)

struct virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

struct blk_slot {
    struct virtio_blk_req_hdr hdr __attribute__((aligned(16)));
    volatile uint8_t status;
    uint64_t sector;
    struct blk_bio *bio;
    uint16_t head;
    uint16_t nr_descs;
    uint16_t descs[BLK_MAX_REQ_DESCS];
};

struct blk_done {
    struct blk_bio *bio;
    void (*cb)(struct blk_bio *bio, void *arg);
    void *cb_arg;
};

static struct virtio_dev blk_dev;
static struct virtq blk_vq;
static uint64_t blk_sectors = 0;
static bool blk_ready = false;
static bool blk_irq_enabled = false;
static bool blk_has_flush = false;

static struct spinlock blk_lock = SPINLOCK_INIT("virtio_blk");
static int blk_waiters; // Sleep channel when slots or descriptors are exhausted

static struct blk_slot slots[BLK_MAX_SLOTS];
static uint16_t free_slots[BLK_MAX_SLOTS];
static uint32_t free_slot_top = 0;

static uint16_t free_descs[BLK_QUEUE_SIZE];
static uint32_t free_desc_top = 0;

static int16_t desc_to_slot[BLK_QUEUE_SIZE];

static uint64_t blk_inflight = 0;
static struct virtio_blk_stats blk_stats;

static bool can_sleep_locked(void)
{
    struct cpu *c = smp_cpu();
    struct process *p = proc_current();
    return blk_irq_enabled && c->intena && c->noff == 1 && !c->in_irq &&
           p != NULL && p != c->idle;
}

static uint32_t blk_drain_locked(struct blk_done *done, uint32_t max_done)
{
    uint32_t n = 0;
    uint32_t used_id = 0;
    uint32_t used_len = 0;

    while (n < max_done && virtq_pop(&blk_vq, &used_id, &used_len)) {
        if (used_id >= blk_vq.size) {
            continue;
        }
        int s = desc_to_slot[used_id];
        if (s < 0 || s >= (int)BLK_MAX_SLOTS) {
            continue;
        }
        desc_to_slot[used_id] = -1;

        struct blk_slot *sl = &slots[s];
        uint8_t status = sl->status;
        struct blk_bio *bio = sl->bio;
        sl->bio = NULL;

        TRACE(TRACE_BLK_DONE, sl->sector, status, 0);

        for (uint16_t i = 0; i < sl->nr_descs; i++) {
            free_descs[free_desc_top++] = sl->descs[i];
        }
        sl->nr_descs = 0;
        free_slots[free_slot_top++] = (uint16_t)s;
        if (blk_inflight > 0) {
            blk_inflight--;
        }

        if (bio) {
            done[n].bio = bio;
            done[n].cb = bio->cb;
            done[n].cb_arg = bio->cb_arg;
            bio->error = (status == 0) ? 0 : -EIO;
            __atomic_store_n(&bio->done, 1, __ATOMIC_RELEASE);
            n++;
        }
    }
    return n;
}

static void blk_finish_done(const struct blk_done *done, uint32_t n)
{
    if (n == 0) {
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (done[i].cb) {
            done[i].cb(done[i].bio, done[i].cb_arg);
        }
        proc_wakeup_io(done[i].bio);
    }
    proc_wakeup_io(&blk_waiters);
}

static void blk_irq_handler(void *arg)
{
    (void)arg;
    struct blk_done done[BLK_MAX_SLOTS];

    spin_lock(&blk_lock);
    uint32_t isr = virtio_mmio_ack(&blk_dev);
    if (!isr) {
        spin_unlock(&blk_lock);
        return;
    }
    blk_stats.irqs++;
    uint32_t n = blk_drain_locked(done, BLK_MAX_SLOTS);
    spin_unlock(&blk_lock);

    blk_finish_done(done, n);
}

bool virtio_blk_init(void)
{
    int slot = 0;
    while (virtio_mmio_find(VIRTIO_DEV_BLK, &slot, &blk_dev)) {
        if (!virtio_mmio_begin(&blk_dev, VIRTIO_BLK_F_FLUSH)) {
            continue;
        }
        blk_has_flush = (virtio_mmio_device_features(&blk_dev) & VIRTIO_BLK_F_FLUSH) != 0;

        if (!virtio_mmio_queue(&blk_dev, 0, BLK_QUEUE_SIZE, &blk_vq)) {
            continue;
        }
        if (blk_vq.size < 4 || blk_vq.size > BLK_QUEUE_SIZE) {
            continue;
        }

        virtio_mmio_ready(&blk_dev);

        uint32_t cap_lo = virtio_cfg_read32(&blk_dev, 0);
        uint32_t cap_hi = virtio_cfg_read32(&blk_dev, 4);
        blk_sectors = ((uint64_t)cap_hi << 32) | cap_lo;

        free_slot_top = 0;
        for (int i = (int)BLK_MAX_SLOTS - 1; i >= 0; i--) {
            free_slots[free_slot_top++] = (uint16_t)i;
        }
        free_desc_top = 0;
        for (int i = (int)blk_vq.size - 1; i >= 0; i--) {
            free_descs[free_desc_top++] = (uint16_t)i;
            desc_to_slot[i] = -1;
        }

        blk_inflight = 0;
        memset(&blk_stats, 0, sizeof(blk_stats));
        blk_stats.queue_size = blk_vq.size;
        blk_stats.has_flush = blk_has_flush ? 1U : 0U;
        blk_ready = true;
        return true;
    }
    return false;
}

void virtio_blk_irq_ready(void)
{
    if (!blk_ready || blk_irq_enabled) {
        return;
    }
    virtio_mmio_set_irq(&blk_dev, blk_irq_handler, NULL);
    spin_lock(&blk_lock);
    blk_irq_enabled = true;
    blk_stats.irq_mode = 1U;
    spin_unlock(&blk_lock);
}

uint64_t virtio_blk_capacity_sectors(void)
{
    return blk_sectors;
}

bool virtio_blk_has_flush(void)
{
    return blk_has_flush;
}

void virtio_blk_get_stats(struct virtio_blk_stats *out)
{
    if (!out) {
        return;
    }
    spin_lock(&blk_lock);
    *out = blk_stats;
    spin_unlock(&blk_lock);
}

static uint32_t translate_seg(const void *ptr, uint32_t len, paddr_t *pas, uint32_t *lens, uint32_t max_parts)
{
    vaddr_t va = (vaddr_t)(uintptr_t)ptr;
    uint32_t left = len;
    uint32_t parts = 0;

    while (left > 0) {
        if (parts >= max_parts) {
            return 0;
        }
        uint32_t page_off = (uint32_t)(va & (PAGE_SIZE - 1));
        uint32_t chunk = (uint32_t)PAGE_SIZE - page_off;
        if (chunk > left) {
            chunk = left;
        }
        paddr_t pa = 0;
        if (!vmm_translate(vmm_kernel_root(), va, &pa, NULL)) {
            return 0;
        }
        pas[parts] = pa;
        lens[parts] = chunk;
        parts++;
        va += chunk;
        left -= chunk;
    }
    return parts;
}

int virtio_blk_submit(struct blk_bio *bio)
{
    if (!blk_ready || !bio) {
        return -EIO;
    }

    bool is_flush = (bio->flags & BLK_BIO_FLUSH) != 0;
    bool is_write = (bio->flags & BLK_BIO_WRITE) != 0;
    bool nowait = (bio->flags & BLK_BIO_NOWAIT) != 0;
    blk_note_io();

    paddr_t seg_pas[BLK_MAX_DATA_DESCS];
    uint32_t seg_lens[BLK_MAX_DATA_DESCS];
    uint32_t nr_data_descs = 0;
    uint64_t total_sectors = 0;

    if (is_flush) {
        if (bio->nr_segs != 0) {
            return -EINVAL;
        }
        if (!blk_has_flush) {
            bio->error = 0;
            __atomic_store_n(&bio->done, 1, __ATOMIC_RELEASE);
            if (bio->cb) {
                bio->cb(bio, bio->cb_arg);
            }
            return 0;
        }
    } else {
        if (bio->nr_segs == 0 || bio->nr_segs > BLK_MAX_SEGS) {
            return -EINVAL;
        }
        for (uint32_t i = 0; i < bio->nr_segs; i++) {
            uint32_t len = bio->segs[i].len;
            if (len == 0 || (len % VIRTIO_BLK_SECTOR_SIZE) != 0) {
                return -EINVAL;
            }
            uint32_t parts = translate_seg(bio->segs[i].buf, len,
                                           &seg_pas[nr_data_descs],
                                           &seg_lens[nr_data_descs],
                                           BLK_MAX_DATA_DESCS - nr_data_descs);
            if (parts == 0) {
                return -EINVAL;
            }
            nr_data_descs += parts;
            total_sectors += len / VIRTIO_BLK_SECTOR_SIZE;
        }
        if (bio->sector > blk_sectors || total_sectors > blk_sectors - bio->sector) {
            return -EINVAL;
        }
    }

    uint32_t need_descs = nr_data_descs + 2U;
    if (need_descs > blk_vq.size) {
        return -EINVAL;
    }

    bio->error = 0;
    __atomic_store_n(&bio->done, 0, __ATOMIC_RELEASE);

    spin_lock(&blk_lock);
    while (free_slot_top == 0 || free_desc_top < need_descs) {
        if (nowait) {
            spin_unlock(&blk_lock);
            return -EAGAIN;
        }
        if (can_sleep_locked()) {
            proc_sleep(&blk_waiters, &blk_lock, 0, false);
        } else {
            struct blk_done done[BLK_MAX_SLOTS];
            uint32_t n = blk_drain_locked(done, BLK_MAX_SLOTS);
            spin_unlock(&blk_lock);
            blk_finish_done(done, n);
            if (n == 0) {
                __asm__ __volatile__("" ::: "memory");
            }
            spin_lock(&blk_lock);
        }
    }

    uint16_t slot_idx = free_slots[--free_slot_top];
    struct blk_slot *sl = &slots[slot_idx];
    sl->nr_descs = (uint16_t)need_descs;
    for (uint32_t i = 0; i < need_descs; i++) {
        sl->descs[i] = free_descs[--free_desc_top];
    }

    uint16_t head = sl->descs[0];
    sl->head = head;
    sl->bio = bio;
    sl->sector = bio->sector;
    sl->hdr.type = is_flush ? VIRTIO_BLK_T_FLUSH : (is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN);
    sl->hdr.reserved = 0;
    sl->hdr.sector = is_flush ? 0 : bio->sector;
    sl->status = 0xff;
    desc_to_slot[head] = (int16_t)slot_idx;

    // Header descriptor (device reads)
    blk_vq.desc[head].addr = (uint64_t)(uintptr_t)&sl->hdr;
    blk_vq.desc[head].len = sizeof(sl->hdr);
    blk_vq.desc[head].flags = VRING_DESC_F_NEXT;
    blk_vq.desc[head].next = sl->descs[1];

    // Data descriptors
    for (uint32_t i = 0; i < nr_data_descs; i++) {
        uint16_t d = sl->descs[1 + i];
        blk_vq.desc[d].addr = (uint64_t)seg_pas[i];
        blk_vq.desc[d].len = seg_lens[i];
        blk_vq.desc[d].flags = VRING_DESC_F_NEXT | (is_write ? 0 : VRING_DESC_F_WRITE);
        blk_vq.desc[d].next = sl->descs[2 + i];
    }

    // Status descriptor (device writes)
    uint16_t st_d = sl->descs[need_descs - 1];
    blk_vq.desc[st_d].addr = (uint64_t)(uintptr_t)&sl->status;
    blk_vq.desc[st_d].len = 1;
    blk_vq.desc[st_d].flags = VRING_DESC_F_WRITE;
    blk_vq.desc[st_d].next = 0;

    blk_stats.requests++;
    if (is_flush) {
        blk_stats.flushes++;
    } else if (is_write) {
        blk_stats.write_sectors += total_sectors;
    } else {
        blk_stats.read_sectors += total_sectors;
    }
    blk_inflight++;
    if (blk_inflight > blk_stats.max_inflight) {
        blk_stats.max_inflight = blk_inflight;
    }

    TRACE(TRACE_BLK_SUBMIT, sl->sector, total_sectors, is_flush ? 2 : (is_write ? 1 : 0));
    virtq_push(&blk_vq, head);
    spin_unlock(&blk_lock);
    // The ring already holds the request: the kick needs no lock, and under emulation the
    // device may serve the request inside this write
    virtio_mmio_notify(&blk_dev, 0);
    return 0;
}

int virtio_blk_wait(struct blk_bio *bio)
{
    if (!bio) {
        return -EINVAL;
    }
    if (__atomic_load_n(&bio->done, __ATOMIC_ACQUIRE)) {
        return bio->error; // Finished already: set before done was
    }
    spin_lock(&blk_lock);
    while (!__atomic_load_n(&bio->done, __ATOMIC_ACQUIRE)) {
        if (can_sleep_locked()) {
            proc_sleep(bio, &blk_lock, 0, false);
        } else {
            struct blk_done done[BLK_MAX_SLOTS];
            uint32_t n = blk_drain_locked(done, BLK_MAX_SLOTS);
            spin_unlock(&blk_lock);
            blk_finish_done(done, n);
            if (n == 0) {
                __asm__ __volatile__("" ::: "memory");
            }
            spin_lock(&blk_lock);
        }
    }
    int err = bio->error;
    spin_unlock(&blk_lock);
    return err;
}

int virtio_blk_flush(void)
{
    if (!blk_ready) {
        return -EIO;
    }
    if (!blk_has_flush) {
        return 0;
    }
    struct blk_bio bio;
    memset(&bio, 0, sizeof(bio));
    bio.flags = BLK_BIO_FLUSH;
    int err = virtio_blk_submit(&bio);
    if (err != 0) {
        return err;
    }
    return virtio_blk_wait(&bio);
}

static int virtio_blk_rw_sync(uint64_t sector, void *buf, uint32_t len, bool is_write)
{
    struct blk_bio bio;
    memset(&bio, 0, sizeof(bio));
    bio.sector = sector;
    bio.nr_segs = 1;
    bio.flags = is_write ? BLK_BIO_WRITE : 0;
    bio.segs[0].buf = buf;
    bio.segs[0].len = len;
    int err = virtio_blk_submit(&bio);
    if (err != 0) {
        return err;
    }
    return virtio_blk_wait(&bio);
}

int virtio_blk_read_sector(uint64_t sector, void *buf)
{
    return virtio_blk_rw_sync(sector, buf, VIRTIO_BLK_SECTOR_SIZE, false);
}

int virtio_blk_write_sector(uint64_t sector, const void *buf)
{
    return virtio_blk_rw_sync(sector, (void *)(uintptr_t)buf, VIRTIO_BLK_SECTOR_SIZE, true);
}

int virtio_blk_read_block(uint64_t block_no, void *buf)
{
    return virtio_blk_rw_sync(block_no * (PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE), buf, PAGE_SIZE, false);
}

int virtio_blk_write_block(uint64_t block_no, const void *buf)
{
    return virtio_blk_rw_sync(block_no * (PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE),
                              (void *)(uintptr_t)buf, PAGE_SIZE, true);
}
