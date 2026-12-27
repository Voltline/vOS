// FILE: kernel/drivers/blk.c
// Block I/O layer: scatter-gather request merging and async sequential read-ahead

#include "blk.h"
#include "kernel.h"
#include "mm.h"
#include "smp.h"
#include "syscall.h"
#include "virtio.h"
#include "proc.h"
#include "qos.h"
#include "trap.h"

#define SECTORS_PER_BLOCK (BLK_BLOCK_SIZE / BLK_SECTOR_SIZE)

#define RA_SLOTS  32U
#define RA_WINDOW 4U
#define RA_BIOS   8U

enum ra_state {
    RA_FREE = 0,
    RA_INFLIGHT,
    RA_READY,
    RA_INVALID,
};

struct ra_slot {
    uint64_t block;
    enum ra_state state;
    uint32_t last_used;
    int bio_idx;
    int error;
    uint8_t *data;
};

struct ra_bio_ctx {
    struct blk_bio bio;
    bool in_use;
    uint32_t count;
    int slots[RA_WINDOW];
};

static struct spinlock ra_lock = SPINLOCK_INIT("blk_ra");
static struct ra_slot ra_slots[RA_SLOTS];
static struct ra_bio_ctx ra_bios[RA_BIOS];
static uint32_t ra_clock = 0;

static uint64_t last_read_block = (uint64_t)-1;
static uint32_t seq_streak = 0;

static uint64_t blk_ra_hits = 0;
static uint64_t blk_ra_misses = 0;
static uint64_t blk_ra_submitted = 0;
static uint64_t blk_merged_bios = 0;
static uint64_t blk_merged_blocks = 0;

// macOS's policy, simplified: I/O of the background class waits while threads of a higher class
// did I/O within the last THROTTLE_WINDOW_NS, so a backup or an indexer does not slow what the
// user waits for. The wait happens after the system call, holding no locks (a throttled thread
// that held a file system lock would stall the very threads it yields to), and is capped so
// background work still makes progress.
#define THROTTLE_WINDOW_NS 30000000ULL
#define THROTTLE_MAX_NS    250000000ULL
static uint64_t last_fg_io_ns;
static uint64_t blk_throttled, blk_throttled_ns;

void blk_note_io(void)
{
    struct process *p = proc_current();
    if (!p || p->pid == 0) {
        return;
    }
    if (sched_qos_effective(p) <= QOS_BACKGROUND) {
        p->io_throttle = true;
    } else {
        __atomic_store_n(&last_fg_io_ns, monotonic_ns(), __ATOMIC_RELAXED);
    }
}

void blk_throttle(void)
{
    struct process *p = proc_current();
    if (!p->io_throttle) {
        return;
    }
    p->io_throttle = false;
    uint64_t start = monotonic_ns();
    uint64_t now = start;
    for (;;) {
        uint64_t until = __atomic_load_n(&last_fg_io_ns, __ATOMIC_RELAXED) + THROTTLE_WINDOW_NS;
        if (until <= now || now - start >= THROTTLE_MAX_NS || sched_qos_effective(p) > QOS_BACKGROUND) {
            break; // Quiet, waited long enough, or lent a higher class meanwhile
        }
        if (until > start + THROTTLE_MAX_NS) {
            until = start + THROTTLE_MAX_NS;
        }
        if (proc_sleep(&last_fg_io_ns, NULL, until, true) == -EINTR) {
            break;
        }
        now = monotonic_ns();
    }
    if (now != start) {
        __atomic_add_fetch(&blk_throttled, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&blk_throttled_ns, now - start, __ATOMIC_RELAXED);
    }
}

void blk_init(void)
{
    spin_lock(&ra_lock);
    for (uint32_t i = 0; i < RA_SLOTS; i++) {
        ra_slots[i].state = RA_FREE;
        ra_slots[i].block = 0;
        ra_slots[i].last_used = 0;
        ra_slots[i].bio_idx = -1;
        ra_slots[i].error = 0;
        ra_slots[i].data = NULL;
    }
    for (uint32_t i = 0; i < RA_BIOS; i++) {
        ra_bios[i].in_use = false;
        ra_bios[i].count = 0;
    }
    last_read_block = (uint64_t)-1;
    seq_streak = 0;
    blk_ra_hits = 0;
    blk_ra_misses = 0;
    blk_ra_submitted = 0;
    blk_merged_bios = 0;
    blk_merged_blocks = 0;
    spin_unlock(&ra_lock);
}

static int ra_find_locked(uint64_t block_no)
{
    for (uint32_t i = 0; i < RA_SLOTS; i++) {
        if ((ra_slots[i].state == RA_READY || ra_slots[i].state == RA_INFLIGHT) &&
            ra_slots[i].block == block_no) {
            return (int)i;
        }
    }
    return -1;
}

static int ra_alloc_slot_locked(void)
{
    int victim = -1;
    uint32_t oldest = 0xffffffffU;
    for (uint32_t i = 0; i < RA_SLOTS; i++) {
        if (ra_slots[i].state == RA_FREE) {
            return (int)i;
        }
        if (ra_slots[i].state == RA_READY && ra_slots[i].last_used <= oldest) {
            oldest = ra_slots[i].last_used;
            victim = (int)i;
        }
    }
    return victim;
}

static void ra_complete(struct blk_bio *bio, void *arg)
{
    struct ra_bio_ctx *ctx = (struct ra_bio_ctx *)arg;
    int err = bio->error;

    spin_lock(&ra_lock);
    for (uint32_t i = 0; i < ctx->count; i++) {
        struct ra_slot *s = &ra_slots[ctx->slots[i]];
        s->bio_idx = -1;
        if (s->state == RA_INFLIGHT) {
            s->error = err;
            s->state = (err == 0) ? RA_READY : RA_FREE;
            s->last_used = ++ra_clock;
        } else {
            s->state = RA_FREE;
        }
    }
    ctx->in_use = false;
    spin_unlock(&ra_lock);
}

static void ra_trigger(uint64_t start_block)
{
    uint64_t cap_blocks = virtio_blk_capacity_sectors() / SECTORS_PER_BLOCK;
    if (start_block >= cap_blocks) {
        return;
    }

    uint32_t want = RA_WINDOW;
    if (start_block + want > cap_blocks) {
        want = (uint32_t)(cap_blocks - start_block);
    }

    spin_lock(&ra_lock);
    int bidx = -1;
    for (uint32_t i = 0; i < RA_BIOS; i++) {
        if (!ra_bios[i].in_use) {
            bidx = (int)i;
            break;
        }
    }
    if (bidx < 0) {
        spin_unlock(&ra_lock);
        return;
    }

    // Find the first contiguous run starting at start_block that is not cached yet.
    uint32_t offset = 0;
    while (offset < want && ra_find_locked(start_block + offset) >= 0) {
        offset++;
    }
    if (offset >= want) {
        spin_unlock(&ra_lock);
        return;
    }

    uint64_t run_start = start_block + offset;
    struct ra_bio_ctx *ctx = &ra_bios[bidx];
    ctx->count = 0;

    for (uint32_t i = offset; i < want && ctx->count < RA_WINDOW; i++) {
        uint64_t blk = start_block + i;
        if (ra_find_locked(blk) >= 0) {
            break;
        }
        int sidx = ra_alloc_slot_locked();
        if (sidx < 0) {
            break;
        }
        if (!ra_slots[sidx].data) {
            spin_unlock(&ra_lock);
            uint8_t *page = (uint8_t *)(uintptr_t)alloc_page();
            spin_lock(&ra_lock);
            if (!ra_slots[sidx].data) {
                ra_slots[sidx].data = page;
            } else {
                free_page((paddr_t)(uintptr_t)page);
            }
            if (ra_slots[sidx].state != RA_FREE && ra_slots[sidx].state != RA_READY) {
                break;
            }
            if (ra_find_locked(blk) >= 0) {
                break;
            }
        }
        ra_slots[sidx].block = blk;
        ra_slots[sidx].state = RA_INFLIGHT;
        ra_slots[sidx].bio_idx = bidx;
        ra_slots[sidx].error = 0;
        ra_slots[sidx].last_used = ++ra_clock;
        ctx->slots[ctx->count++] = sidx;
    }

    if (ctx->count == 0) {
        spin_unlock(&ra_lock);
        return;
    }

    ctx->in_use = true;
    memset(&ctx->bio, 0, sizeof(ctx->bio));
    ctx->bio.sector = run_start * SECTORS_PER_BLOCK;
    ctx->bio.nr_segs = ctx->count;
    ctx->bio.flags = BLK_BIO_NOWAIT;
    ctx->bio.cb = ra_complete;
    ctx->bio.cb_arg = ctx;
    for (uint32_t i = 0; i < ctx->count; i++) {
        ctx->bio.segs[i].buf = ra_slots[ctx->slots[i]].data;
        ctx->bio.segs[i].len = BLK_BLOCK_SIZE;
    }
    blk_ra_submitted += ctx->count;
    if (ctx->count > 1) {
        blk_merged_bios++;
        blk_merged_blocks += ctx->count;
    }
    spin_unlock(&ra_lock);

    int err = virtio_blk_submit(&ctx->bio);
    if (err != 0) {
        spin_lock(&ra_lock);
        for (uint32_t i = 0; i < ctx->count; i++) {
            struct ra_slot *s = &ra_slots[ctx->slots[i]];
            s->bio_idx = -1;
            s->state = RA_FREE;
        }
        ctx->in_use = false;
        blk_ra_submitted -= ctx->count;
        spin_unlock(&ra_lock);
    }
}

static void ra_invalidate_range(uint64_t start_block, uint32_t count)
{
    uint64_t end_block = start_block + count;
    for (;;) {
        int wait_bidx = -1;
        spin_lock(&ra_lock);
        for (uint32_t i = 0; i < RA_SLOTS; i++) {
            struct ra_slot *s = &ra_slots[i];
            if (s->state == RA_FREE || s->block < start_block || s->block >= end_block) {
                continue;
            }
            if (s->state == RA_READY) {
                s->state = RA_FREE;
            } else if (s->state == RA_INFLIGHT) {
                s->state = RA_INVALID;
                wait_bidx = s->bio_idx;
                break;
            } else if (s->state == RA_INVALID && s->bio_idx >= 0) {
                wait_bidx = s->bio_idx;
                break;
            }
        }
        spin_unlock(&ra_lock);

        if (wait_bidx < 0) {
            return;
        }
        virtio_blk_wait(&ra_bios[wait_bidx].bio);
    }
}

int blk_read_block(uint64_t block_no, void *buf)
{
    bool do_ra = false;

    spin_lock(&ra_lock);
    if (block_no == last_read_block + 1) {
        if (seq_streak < 16) {
            seq_streak++;
        }
    } else if (block_no != last_read_block) {
        seq_streak = 1;
    }
    last_read_block = block_no;
    if (seq_streak >= 2) {
        do_ra = true;
    }

    int sidx = ra_find_locked(block_no);
    if (sidx >= 0) {
        struct ra_slot *s = &ra_slots[sidx];
        if (s->state == RA_READY) {
            int err = s->error;
            if (err == 0) {
                memcpy(buf, s->data, BLK_BLOCK_SIZE);
            }
            s->last_used = ++ra_clock;
            blk_ra_hits++;
            spin_unlock(&ra_lock);
            if (do_ra) {
                ra_trigger(block_no + 1);
            }
            return err;
        }
        int bidx = s->bio_idx;
        spin_unlock(&ra_lock);
        if (bidx >= 0) {
            virtio_blk_wait(&ra_bios[bidx].bio);
            spin_lock(&ra_lock);
            if (s->state == RA_READY && s->block == block_no && s->error == 0) {
                memcpy(buf, s->data, BLK_BLOCK_SIZE);
                s->last_used = ++ra_clock;
                blk_ra_hits++;
                spin_unlock(&ra_lock);
                if (do_ra) {
                    ra_trigger(block_no + 1);
                }
                return 0;
            }
            spin_unlock(&ra_lock);
        }
    } else {
        blk_ra_misses++;
        spin_unlock(&ra_lock);
    }

    int err = virtio_blk_read_block(block_no, buf);
    if (err == 0 && do_ra) {
        ra_trigger(block_no + 1);
    }
    return err;
}

int blk_write_block(uint64_t block_no, const void *buf)
{
    ra_invalidate_range(block_no, 1);
    return virtio_blk_write_block(block_no, buf);
}

static int blk_rw_blocks(uint64_t start_block, void **bufs, uint32_t count, bool is_write)
{
    if (count == 0) {
        return 0;
    }
    if (is_write) {
        ra_invalidate_range(start_block, count);
    }

    uint32_t done = 0;
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > BLK_MAX_SEGS) {
            chunk = BLK_MAX_SEGS;
        }
        struct blk_bio bio;
        memset(&bio, 0, sizeof(bio));
        bio.sector = (start_block + done) * SECTORS_PER_BLOCK;
        bio.nr_segs = chunk;
        bio.flags = is_write ? BLK_BIO_WRITE : 0;
        for (uint32_t i = 0; i < chunk; i++) {
            bio.segs[i].buf = bufs[done + i];
            bio.segs[i].len = BLK_BLOCK_SIZE;
        }
        if (chunk > 1) {
            spin_lock(&ra_lock);
            blk_merged_bios++;
            blk_merged_blocks += chunk;
            spin_unlock(&ra_lock);
        }
        int err = virtio_blk_submit(&bio);
        if (err != 0) {
            return err;
        }
        err = virtio_blk_wait(&bio);
        if (err != 0) {
            return err;
        }
        done += chunk;
    }
    return 0;
}

int blk_read_blocks(uint64_t start_block, void **bufs, uint32_t count)
{
    return blk_rw_blocks(start_block, bufs, count, false);
}

int blk_write_blocks(uint64_t start_block, const void **bufs, uint32_t count)
{
    return blk_rw_blocks(start_block, (void **)(uintptr_t)bufs, count, true);
}

static int blk_rw_contig(uint64_t start_block, void *buf, uint32_t count, bool is_write)
{
    if (count == 0) {
        return 0;
    }
    if (is_write) {
        ra_invalidate_range(start_block, count);
    }

    uint8_t *p = (uint8_t *)buf;
    uint32_t done = 0;
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > BLK_MAX_SEGS) {
            chunk = BLK_MAX_SEGS;
        }
        struct blk_bio bio;
        memset(&bio, 0, sizeof(bio));
        bio.sector = (start_block + done) * SECTORS_PER_BLOCK;
        bio.nr_segs = chunk;
        bio.flags = is_write ? BLK_BIO_WRITE : 0;
        for (uint32_t i = 0; i < chunk; i++) {
            bio.segs[i].buf = p + (size_t)(done + i) * BLK_BLOCK_SIZE;
            bio.segs[i].len = BLK_BLOCK_SIZE;
        }
        if (chunk > 1) {
            spin_lock(&ra_lock);
            blk_merged_bios++;
            blk_merged_blocks += chunk;
            spin_unlock(&ra_lock);
        }
        int err = virtio_blk_submit(&bio);
        if (err != 0) {
            return err;
        }
        err = virtio_blk_wait(&bio);
        if (err != 0) {
            return err;
        }
        done += chunk;
    }
    return 0;
}

int blk_read_contig(uint64_t start_block, void *buf, uint32_t count)
{
    return blk_rw_contig(start_block, buf, count, false);
}

int blk_write_contig(uint64_t start_block, const void *buf, uint32_t count)
{
    return blk_rw_contig(start_block, (void *)(uintptr_t)buf, count, true);
}

int blk_flush(void)
{
    return virtio_blk_flush();
}

static size_t append_kv(char *buf, size_t max, size_t pos, const char *key, uint64_t val)
{
    while (*key && pos + 1 < max) {
        buf[pos++] = *key++;
    }
    if (pos + 1 < max) {
        buf[pos++] = '=';
    }
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char)('0' + val % 10);
        val /= 10;
    } while (val && n < 24);
    while (n > 0 && pos + 1 < max) {
        buf[pos++] = digits[--n];
    }
    if (pos + 1 < max) {
        buf[pos++] = '\n';
    }
    buf[pos] = '\0';
    return pos;
}

size_t blk_proc_status(char *buf, size_t max)
{
    if (!buf || max == 0) {
        return 0;
    }
    struct virtio_blk_stats st;
    virtio_blk_get_stats(&st);

    spin_lock(&ra_lock);
    uint64_t ra_hits = blk_ra_hits;
    uint64_t ra_misses = blk_ra_misses;
    uint64_t ra_submitted = blk_ra_submitted;
    uint64_t merged_bios = blk_merged_bios;
    uint64_t merged_blocks = blk_merged_blocks;
    spin_unlock(&ra_lock);

    size_t pos = 0;
    pos = append_kv(buf, max, pos, "irq_mode", st.irq_mode);
    pos = append_kv(buf, max, pos, "has_flush", st.has_flush);
    pos = append_kv(buf, max, pos, "queue_size", st.queue_size);
    pos = append_kv(buf, max, pos, "max_inflight", st.max_inflight);
    pos = append_kv(buf, max, pos, "requests", st.requests);
    pos = append_kv(buf, max, pos, "read_sectors", st.read_sectors);
    pos = append_kv(buf, max, pos, "write_sectors", st.write_sectors);
    pos = append_kv(buf, max, pos, "irqs", st.irqs);
    pos = append_kv(buf, max, pos, "flushes", st.flushes);
    pos = append_kv(buf, max, pos, "throttled", __atomic_load_n(&blk_throttled, __ATOMIC_RELAXED));
    pos = append_kv(buf, max, pos, "throttled_ms", __atomic_load_n(&blk_throttled_ns, __ATOMIC_RELAXED) / 1000000);
    pos = append_kv(buf, max, pos, "ra_hits", ra_hits);
    pos = append_kv(buf, max, pos, "ra_misses", ra_misses);
    pos = append_kv(buf, max, pos, "ra_submitted", ra_submitted);
    pos = append_kv(buf, max, pos, "merged_bios", merged_bios);
    pos = append_kv(buf, max, pos, "merged_blocks", merged_blocks);
    return pos;
}
