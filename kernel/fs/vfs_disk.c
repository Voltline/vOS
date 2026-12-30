// FILE: kernel/fs/vfs_disk.c
// Persistent vFS v4 file system over VirtIO-blk with an ordered metadata journal
// and write-back block cache (falls back to legacy vFS v3 write-through on mount).

#include "blk.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "vfs.h"
#include "vfs_disk.h"
#include "virtio.h"

#define BLOCK_SIZE       VFS_DISK_BLOCK_SIZE
#define PTRS_PER_BLOCK   (BLOCK_SIZE / sizeof(uint32_t))
#define REFCNTS_PER_BLOCK (BLOCK_SIZE / sizeof(uint16_t))
#define DIND_BASE        (VFS_DISK_DIRECT_BLOCKS + PTRS_PER_BLOCK)
#define MAX_FILE_SIZE    ((DIND_BASE + (uint64_t)PTRS_PER_BLOCK * PTRS_PER_BLOCK) * BLOCK_SIZE)
#define INODES_PER_BLOCK (BLOCK_SIZE / sizeof(struct vfs_disk_inode))

#define VFS_J_COMMIT_META_THRESH  32U
#define VFS_J_COMMIT_DATA_THRESH  128U
#define VFS_J_COMMIT_TICKS        50UL

_Static_assert(sizeof(struct vfs_disk_inode) == 128, "on-disk inode size");
_Static_assert(sizeof(struct vfs_j_super) <= BLOCK_SIZE, "journal superblock fits in one block");
_Static_assert(sizeof(struct vfs_j_desc) <= BLOCK_SIZE, "journal descriptor fits in one block");
_Static_assert(sizeof(struct vfs_j_commit) <= BLOCK_SIZE, "journal commit fits in one block");

static struct vfs_superblock sb;
static uint32_t mounted_version = 0;
static bool journal_enabled = false;
static bool csum_enabled = false;
static bool has_extents = false;
static bool has_reflink = false;
static bool mounted_readonly = false;

// Level 3 re-entrant backend lock (strictly ordered below ns_lock and vn->lock).
static struct spinlock disk_guard = SPINLOCK_INIT("vfs_disk");
static int disk_locked = 0;
static struct process *disk_owner = NULL;
static int disk_depth = 0;

static void disk_lock_acquire(void)
{
    struct process *me = proc_current();
    spin_lock(&disk_guard);
    if (disk_locked && disk_owner == me) {
        disk_depth++;
        spin_unlock(&disk_guard);
        return;
    }
    while (disk_locked) {
        spin_unlock(&disk_guard);
        bool freed = proc_spin_on_owner(&disk_locked, &disk_owner);
        spin_lock(&disk_guard);
        if (!freed && disk_locked) {
            proc_sleep(&disk_locked, &disk_guard, 0, false);
        }
    }
    disk_locked = 1;
    disk_owner = me;
    disk_depth = 1;
    spin_unlock(&disk_guard);
}

static void disk_lock_release(void)
{
    spin_lock(&disk_guard);
    if (--disk_depth == 0) {
        disk_locked = 0;
        disk_owner = NULL;
        spin_unlock(&disk_guard);
        proc_wakeup_one(&disk_locked);
        return;
    }
    spin_unlock(&disk_guard);
}

static uint8_t *bitmap;                     // Active allocation bitmap
static uint8_t *checkpoint_bitmap;          // Bitmap as of last checkpoint (prevents reuse before checkpoint)
static bool *bitmap_dirty;                  // Dirty in current uncommitted tx
static bool *checkpoint_bitmap_dirty;       // Committed to journal, pending checkpoint home write

static struct vfs_disk_inode *inode_table;  // Whole inode table
static bool *inode_dirty;                   // Dirty in current uncommitted tx
static bool *checkpoint_inode_dirty;        // Committed to journal, pending checkpoint home write

static uint32_t *csum_table;                // v5 metadata CRC32 table (1 u32 per disk block)
static bool *checkpoint_csum_dirty;         // Committed csum blocks pending checkpoint home write

static uint16_t *refcnt_table;              // v5 block refcount table (1 u16 per disk block)
static bool *refcnt_dirty;                  // Dirty in current uncommitted tx
static bool *checkpoint_refcnt_dirty;       // Committed refcnt blocks pending checkpoint home write

static uint8_t ext_scratch[BLOCK_SIZE] __attribute__((aligned(4096)));
static uint8_t cow_scratch[BLOCK_SIZE] __attribute__((aligned(4096)));

static struct vnode **vnode_table;          // In-memory vnode per inode
static uint32_t free_blocks;
static uint32_t alloc_hint;

// Journal ring state
static uint32_t j_ring_base = 0;
static uint32_t j_ring_blocks = 0;
static uint32_t j_tail = 0;
static uint32_t j_ring_used = 0;
static uint64_t j_seq = 1;
static int tx_depth = 0;
static uint64_t first_dirty_tick = 0;

// Journal scratch buffers in .bss (never put 4 KiB blocks on kernel stacks)
static uint8_t j_sb_buf[BLOCK_SIZE] __attribute__((aligned(4096)));
static uint8_t j_desc_buf[BLOCK_SIZE] __attribute__((aligned(4096)));
static uint8_t j_commit_buf[BLOCK_SIZE] __attribute__((aligned(4096)));
static uint8_t j_replay_buf[BLOCK_SIZE] __attribute__((aligned(4096)));

// Telemetry for /proc/vos/fs
static uint64_t stat_journal_bios; // Descriptor + payload, excluding commit records
static uint64_t stat_tx_commits = 0;
static uint64_t stat_tx_blocks = 0;
static uint64_t stat_checkpoints = 0;
static uint64_t stat_replayed_tx = 0;
static uint64_t stat_replayed_blocks = 0;
static uint64_t stat_cache_hits = 0;
static uint64_t stat_cache_misses = 0;
static uint64_t stat_data_flushes = 0;
static uint64_t stat_csum_checks = 0;
static uint64_t stat_csum_errors = 0;
static uint64_t stat_reflink_clones = 0;

static const struct vnode_ops disk_file_ops;
static const struct vnode_ops disk_dir_ops;
static const struct vnode_ops disk_symlink_ops;

// ===== IEEE 802.3 CRC32 (table-driven, matches Python zlib.crc32) =====

static uint32_t crc32_tab[256];
static bool crc32_tab_ready = false;

static void crc32_init_tab(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int b = 0; b < 8; b++) {
            c = (c & 1U) ? ((c >> 1) ^ 0xedb88320U) : (c >> 1);
        }
        crc32_tab[i] = c;
    }
    crc32_tab_ready = true;
}

static uint32_t crc32_update(uint32_t crc, const void *buf, size_t len)
{
    if (!crc32_tab_ready) {
        crc32_init_tab();
    }
    const uint8_t *p = (const uint8_t *)buf;
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc = crc32_tab[(crc ^ p[i]) & 0xffU] ^ (crc >> 8);
    }
    return ~crc;
}

// ===== Block cache =====

#define CACHE_SETS 256U
#define CACHE_WAYS 16U

struct cache_entry {
    uint32_t block; // 0 = empty (block 0 is never cached)
    uint32_t last_used;
    uint8_t *data;
    bool dirty_data;       // Regular/symlink data: safe to flush anytime, MUST flush before commit
    bool dirty_meta;       // Metadata in current uncommitted tx: MUST NOT write home before commit
    bool checkpoint_dirty; // Committed to journal, pending home write on checkpoint
};

static struct cache_entry cache[CACHE_SETS][CACHE_WAYS];
static uint32_t cache_clock;

static int journal_checkpoint(void);

// Blocks marked dirty since the last count, and the blocks that count found dirty: never fewer
// than the blocks dirty now, since a block becomes dirty only through mark_dirty_tick().
static uint32_t dirty_marks = 0;

static void mark_dirty_tick(void)
{
    if (first_dirty_tick == 0) {
        first_dirty_tick = timer_ticks();
    }
    dirty_marks++;
}

static uint32_t count_dirty_data(void)
{
    uint32_t n = 0;
    for (uint32_t s = 0; s < CACHE_SETS; s++) {
        for (uint32_t w = 0; w < CACHE_WAYS; w++) {
            if (cache[s][w].block != 0 && cache[s][w].dirty_data) {
                n++;
            }
        }
    }
    return n;
}

static uint32_t count_dirty_meta(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < sb.bitmap_blocks; i++) {
        if (bitmap_dirty && bitmap_dirty[i]) {
            n++;
        }
    }
    for (uint32_t i = 0; i < sb.inode_blocks; i++) {
        if (inode_dirty && inode_dirty[i]) {
            n++;
        }
    }
    if (has_reflink && refcnt_dirty) {
        for (uint32_t i = 0; i < sb.refcnt_blocks; i++) {
            if (refcnt_dirty[i]) {
                n++;
            }
        }
    }
    for (uint32_t s = 0; s < CACHE_SETS; s++) {
        for (uint32_t w = 0; w < CACHE_WAYS; w++) {
            if (cache[s][w].block != 0 && cache[s][w].dirty_meta) {
                n++;
            }
        }
    }
    return n;
}

static struct cache_entry *pick_victim(struct cache_entry *set)
{
    for (int pass = 0; pass < 4; pass++) {
        struct cache_entry *clean = NULL;
        struct cache_entry *ddata = NULL;
        for (uint32_t i = 0; i < CACHE_WAYS; i++) {
            struct cache_entry *e = &set[i];
            if (e->block == 0) {
                return e;
            }
            if (!e->dirty_data && !e->dirty_meta && !e->checkpoint_dirty) {
                if (!clean || e->last_used < clean->last_used) {
                    clean = e;
                }
            } else if (e->dirty_data && !e->dirty_meta && !e->checkpoint_dirty) {
                if (!ddata || e->last_used < ddata->last_used) {
                    ddata = e;
                }
            }
        }
        if (clean) {
            return clean;
        }
        if (ddata) {
            if (blk_write_block(ddata->block, ddata->data) != 0) {
                return NULL;
            }
            ddata->dirty_data = false;
            stat_data_flushes++;
            return ddata;
        }
        if (journal_enabled) {
            if (pass == 0 || pass == 1) {
                journal_checkpoint();
                continue;
            }
            if (pass == 2) {
                vfs_disk_sync_all();
                continue;
            }
        }
        break;
    }
    return NULL;
}

// Return the cached entry for `block`, valid until the next cache_get(). If `load` is false
// the caller will overwrite the whole block. Returns NULL on an I/O or checksum error.
static struct cache_entry *cache_get_entry(uint32_t block, bool load, bool verify_meta)
{
    uint32_t set_idx = (block * 2654435761U) >> 24;
    struct cache_entry *set = cache[set_idx];
    for (uint32_t i = 0; i < CACHE_WAYS; i++) {
        if (set[i].block == block) {
            set[i].last_used = ++cache_clock;
            stat_cache_hits++;
            return &set[i];
        }
    }
    stat_cache_misses++;
    struct cache_entry *victim = pick_victim(set);
    if (!victim) {
        return NULL;
    }
    if (!victim->data) {
        victim->data = (uint8_t *)(uintptr_t)alloc_page();
    }
    victim->block = 0;
    victim->dirty_data = false;
    victim->dirty_meta = false;
    victim->checkpoint_dirty = false;
    if (load) {
        if (blk_read_block(block, victim->data) != 0) {
            return NULL;
        }
        if (verify_meta && csum_enabled && block < sb.total_blocks) {
            uint32_t got = crc32_update(0, victim->data, BLOCK_SIZE);
            stat_csum_checks++;
            if (got != csum_table[block]) {
                stat_csum_errors++;
                printf("[DISK] metadata checksum mismatch on block %u (got=%x expect=%x)\n",
                       block, got, csum_table[block]);
                return NULL;
            }
        }
    }
    victim->block = block;
    victim->last_used = ++cache_clock;
    return victim;
}

static uint8_t *cache_get(uint32_t block, bool load)
{
    struct cache_entry *e = cache_get_entry(block, load, false);
    return e ? e->data : NULL;
}

static uint8_t *cache_get_meta(uint32_t block)
{
    struct cache_entry *e = cache_get_entry(block, true, true);
    return e ? e->data : NULL;
}

static bool write_data_block(uint32_t block, const void *data)
{
    struct cache_entry *e = cache_get_entry(block, false, false);
    if (!e) {
        return false;
    }
    if (e->data != data) {
        memcpy(e->data, data, BLOCK_SIZE);
    }
    if (!journal_enabled) {
        return blk_write_block(block, e->data) == 0;
    }
    e->dirty_data = true;
    mark_dirty_tick();
    return true;
}

static bool write_meta_block(uint32_t block, const void *data)
{
    struct cache_entry *e = cache_get_entry(block, false, false);
    if (!e) {
        return false;
    }
    if (e->data != data) {
        memcpy(e->data, data, BLOCK_SIZE);
    }
    if (!journal_enabled) {
        return blk_write_block(block, e->data) == 0;
    }
    e->dirty_meta = true;
    mark_dirty_tick();
    return true;
}

// ===== Ordered metadata journal =====

static int write_journal_super(uint32_t head, uint64_t start_seq)
{
    memset(j_sb_buf, 0, BLOCK_SIZE);
    struct vfs_j_super *js = (struct vfs_j_super *)(void *)j_sb_buf;
    js->magic = VFS_J_MAGIC;
    js->version = VFS_J_VERSION;
    js->ring_blocks = j_ring_blocks;
    js->head = head;
    js->start_seq = start_seq;
    js->crc32 = crc32_update(0, j_sb_buf, 24);
    return blk_write_block(sb.journal_start, j_sb_buf);
}

static int flush_all_dirty_data(void)
{
    for (uint32_t s = 0; s < CACHE_SETS; s++) {
        for (uint32_t w = 0; w < CACHE_WAYS; w++) {
            struct cache_entry *e = &cache[s][w];
            if (e->block != 0 && e->dirty_data) {
                if (blk_write_block(e->block, e->data) != 0) {
                    return -EIO;
                }
                e->dirty_data = false;
                stat_data_flushes++;
            }
        }
    }
    return 0;
}

static int journal_checkpoint(void)
{
    if (!journal_enabled) {
        return blk_flush();
    }

    int err = 0;
    for (uint32_t i = 0; i < sb.bitmap_blocks; i++) {
        if (checkpoint_bitmap_dirty[i]) {
            if (blk_write_block(sb.bitmap_start + i, bitmap + (size_t)i * BLOCK_SIZE) != 0) {
                err = -EIO;
            }
        }
    }
    for (uint32_t i = 0; i < sb.inode_blocks; i++) {
        if (checkpoint_inode_dirty[i]) {
            if (blk_write_block(sb.inode_start + i,
                                (const uint8_t *)inode_table + (size_t)i * BLOCK_SIZE) != 0) {
                err = -EIO;
            }
        }
    }
    if (csum_enabled) {
        for (uint32_t i = 0; i < sb.csum_blocks; i++) {
            if (checkpoint_csum_dirty[i]) {
                if (blk_write_block(sb.csum_start + i,
                                    (const uint8_t *)csum_table + (size_t)i * BLOCK_SIZE) != 0) {
                    err = -EIO;
                }
            }
        }
    }
    if (has_reflink && checkpoint_refcnt_dirty) {
        for (uint32_t i = 0; i < sb.refcnt_blocks; i++) {
            if (checkpoint_refcnt_dirty[i]) {
                if (blk_write_block(sb.refcnt_start + i,
                                    (const uint8_t *)refcnt_table + (size_t)i * BLOCK_SIZE) != 0) {
                    err = -EIO;
                }
            }
        }
    }
    for (uint32_t s = 0; s < CACHE_SETS; s++) {
        for (uint32_t w = 0; w < CACHE_WAYS; w++) {
            struct cache_entry *e = &cache[s][w];
            if (e->block != 0 && e->checkpoint_dirty) {
                if (blk_write_block(e->block, e->data) != 0) {
                    err = -EIO;
                }
            }
        }
    }
    if (err != 0) {
        return err;
    }

    // Ensure all home metadata writes reach disk before advancing the journal head.
    err = blk_flush();
    if (err != 0) {
        return err;
    }

    // Do not advance past uncommitted blocks; advance to the start of committed tail.
    if (write_journal_super(j_tail, j_seq) != 0) {
        return -EIO;
    }
    err = blk_flush();
    if (err != 0) {
        return err;
    }

    for (uint32_t i = 0; i < sb.bitmap_blocks; i++) {
        checkpoint_bitmap_dirty[i] = false;
    }
    for (uint32_t i = 0; i < sb.inode_blocks; i++) {
        checkpoint_inode_dirty[i] = false;
    }
    if (csum_enabled) {
        for (uint32_t i = 0; i < sb.csum_blocks; i++) {
            checkpoint_csum_dirty[i] = false;
        }
    }
    if (has_reflink && checkpoint_refcnt_dirty) {
        for (uint32_t i = 0; i < sb.refcnt_blocks; i++) {
            checkpoint_refcnt_dirty[i] = false;
        }
    }
    for (uint32_t s = 0; s < CACHE_SETS; s++) {
        for (uint32_t w = 0; w < CACHE_WAYS; w++) {
            cache[s][w].checkpoint_dirty = false;
        }
    }
    memcpy(checkpoint_bitmap, bitmap, (size_t)sb.bitmap_blocks * BLOCK_SIZE);
    j_ring_used = 0;
    stat_checkpoints++;
    return 0;
}

enum meta_kind { META_BITMAP = 1, META_INODE = 2, META_CACHE = 3, META_CSUM = 4, META_REFCNT = 5 };

struct meta_ref {
    enum meta_kind kind;
    uint32_t idx;
    struct cache_entry *ce;
};

static uint32_t meta_targets[VFS_J_MAX_BLOCKS];
static uint8_t *meta_ptrs[VFS_J_MAX_BLOCKS];
static struct meta_ref meta_refs[VFS_J_MAX_BLOCKS];

static bool batch_add_meta(uint32_t blk, uint8_t *ptr, enum meta_kind kind, uint32_t idx,
                           struct cache_entry *ce, uint32_t *count, uint32_t max_batch)
{
    uint32_t cb = blk / (BLOCK_SIZE / sizeof(uint32_t));
    bool cb_present = !csum_enabled;
    if (csum_enabled) {
        for (uint32_t k = 0; k < *count; k++) {
            if (meta_refs[k].kind == META_CSUM && meta_refs[k].idx == cb) {
                cb_present = true;
                break;
            }
        }
    }
    uint32_t need = cb_present ? 1U : 2U;
    if (*count + need > max_batch) {
        return false;
    }
    meta_targets[*count] = blk;
    meta_ptrs[*count] = ptr;
    meta_refs[*count] = (struct meta_ref){kind, idx, ce};
    (*count)++;
    if (csum_enabled) {
        csum_table[blk] = crc32_update(0, ptr, BLOCK_SIZE);
        if (!cb_present) {
            meta_targets[*count] = sb.csum_start + cb;
            meta_ptrs[*count] = (uint8_t *)csum_table + (size_t)cb * BLOCK_SIZE;
            meta_refs[*count] = (struct meta_ref){META_CSUM, cb, NULL};
            (*count)++;
        }
    }
    return true;
}

int vfs_disk_commit(void)
{
    disk_lock_acquire();
    if (mounted_readonly) {
        disk_lock_release();
        return -EROFS;
    }
    if (!journal_enabled) {
        int r = blk_flush();
        disk_lock_release();
        return r;
    }

    // Ordered mode: flush dirty data blocks to their home locations before committing metadata.
    int err = flush_all_dirty_data();
    if (err != 0) {
        disk_lock_release();
        return err;
    }
    err = blk_flush();
    if (err != 0) {
        disk_lock_release();
        return err;
    }

    uint32_t max_batch = VFS_J_MAX_BLOCKS;
    if (j_ring_blocks <= 2) {
        disk_lock_release();
        return -EIO;
    }
    if (max_batch > j_ring_blocks - 2) {
        max_batch = j_ring_blocks - 2;
    }

    for (;;) {
        uint32_t count = 0;
        bool full = false;
        for (uint32_t i = 0; i < sb.bitmap_blocks && !full; i++) {
            if (bitmap_dirty[i]) {
                if (!batch_add_meta(sb.bitmap_start + i, bitmap + (size_t)i * BLOCK_SIZE,
                                    META_BITMAP, i, NULL, &count, max_batch)) {
                    full = true;
                }
            }
        }
        for (uint32_t i = 0; i < sb.inode_blocks && !full; i++) {
            if (inode_dirty[i]) {
                if (!batch_add_meta(sb.inode_start + i, (uint8_t *)inode_table + (size_t)i * BLOCK_SIZE,
                                    META_INODE, i, NULL, &count, max_batch)) {
                    full = true;
                }
            }
        }
        if (has_reflink && refcnt_dirty) {
            for (uint32_t i = 0; i < sb.refcnt_blocks && !full; i++) {
                if (refcnt_dirty[i]) {
                    if (!batch_add_meta(sb.refcnt_start + i,
                                        (uint8_t *)refcnt_table + (size_t)i * BLOCK_SIZE,
                                        META_REFCNT, i, NULL, &count, max_batch)) {
                        full = true;
                    }
                }
            }
        }
        for (uint32_t s = 0; s < CACHE_SETS && !full; s++) {
            for (uint32_t w = 0; w < CACHE_WAYS && !full; w++) {
                struct cache_entry *e = &cache[s][w];
                if (e->block != 0 && e->dirty_meta) {
                    if (!batch_add_meta(e->block, e->data, META_CACHE, 0, e, &count, max_batch)) {
                        full = true;
                    }
                }
            }
        }

        if (count == 0) {
            first_dirty_tick = 0;
            break;
        }

        // Make room in the journal ring if needed.
        if (j_ring_used + count + 2 > j_ring_blocks) {
            err = journal_checkpoint();
            if (err != 0) {
                break;
            }
        }

        memset(j_desc_buf, 0, BLOCK_SIZE);
        struct vfs_j_desc *jd = (struct vfs_j_desc *)(void *)j_desc_buf;
        jd->magic = VFS_J_HDR_MAGIC;
        jd->count = count;
        jd->seq = j_seq;
        jd->crc32 = 0;
        jd->reserved = 0;
        for (uint32_t i = 0; i < count; i++) {
            jd->target_blocks[i] = meta_targets[i];
        }

        uint32_t crc = crc32_update(0, j_desc_buf, BLOCK_SIZE);
        for (uint32_t i = 0; i < count; i++) {
            crc = crc32_update(crc, meta_ptrs[i], BLOCK_SIZE);
        }
        jd->crc32 = crc;

        // 1. Write descriptor + payload blocks to the journal ring.
        // The descriptor and payload share one durability barrier. Gather
        // adjacent journal slots, splitting at the ring wrap and bio limit.
        // Keep the commit record in its own write after the flush.
        for (uint32_t i = 0; i <= count;) {
            uint32_t slot = (j_tail + i) % j_ring_blocks;
            uint32_t n = count + 1 - i;
            if (n > j_ring_blocks - slot) n = j_ring_blocks - slot;
            if (n > BLK_MAX_SEGS) n = BLK_MAX_SEGS;
            const void *blocks[BLK_MAX_SEGS];
            for (uint32_t k = 0; k < n; k++) {
                blocks[k] = i + k == 0 ? j_desc_buf : meta_ptrs[i + k - 1];
            }
            if (blk_write_blocks(j_ring_base + slot, blocks, n) != 0) {
                j_seq++;
                err = -EIO;
                break;
            }
            stat_journal_bios++;
            i += n;
        }
        if (err != 0) break;
        err = blk_flush();
        if (err != 0) {
            j_seq++;
            break;
        }

        // 2. Write commit block only after descriptor + payloads are durable.
        memset(j_commit_buf, 0, BLOCK_SIZE);
        struct vfs_j_commit *jc = (struct vfs_j_commit *)(void *)j_commit_buf;
        jc->magic = VFS_J_CMT_MAGIC;
        jc->count = count;
        jc->seq = j_seq;
        jc->data_crc32 = crc;
        jc->crc32 = crc32_update(0, j_commit_buf, 20);
        uint32_t c_slot = (j_tail + 1 + count) % j_ring_blocks;
        if (blk_write_block(j_ring_base + c_slot, j_commit_buf) != 0) {
            j_seq++;
            err = -EIO;
            break;
        }
        err = blk_flush();
        if (err != 0) {
            j_seq++;
            break;
        }

        // 3. Move ONLY committed metadata items to checkpoint-pending.
        for (uint32_t i = 0; i < count; i++) {
            struct meta_ref *mr = &meta_refs[i];
            if (mr->kind == META_BITMAP) {
                bitmap_dirty[mr->idx] = false;
                checkpoint_bitmap_dirty[mr->idx] = true;
            } else if (mr->kind == META_INODE) {
                inode_dirty[mr->idx] = false;
                checkpoint_inode_dirty[mr->idx] = true;
            } else if (mr->kind == META_CSUM) {
                checkpoint_csum_dirty[mr->idx] = true;
            } else if (mr->kind == META_REFCNT) {
                refcnt_dirty[mr->idx] = false;
                checkpoint_refcnt_dirty[mr->idx] = true;
            } else {
                mr->ce->dirty_meta = false;
                mr->ce->checkpoint_dirty = true;
            }
        }

        j_tail = (j_tail + count + 2) % j_ring_blocks;
        j_ring_used += count + 2;
        j_seq++;
        stat_tx_commits++;
        stat_tx_blocks += count;

        // Eagerly checkpoint when the ring is at least half full.
        if (j_ring_used >= j_ring_blocks / 2) {
            err = journal_checkpoint();
            if (err != 0) {
                break;
            }
        }
        if (!full && count < max_batch) {
            first_dirty_tick = 0;
            break;
        }
    }
    disk_lock_release();
    return err;
}

int vfs_disk_sync_all(void)
{
    disk_lock_acquire();
    int err = vfs_disk_commit();
    if (err == 0) {
        err = journal_checkpoint();
    }
    disk_lock_release();
    return err;
}

void vfs_disk_tx_begin(void)
{
    disk_lock_acquire();
    tx_depth++;
}

void vfs_disk_tx_end(void)
{
    if (tx_depth > 0) {
        tx_depth--;
    }
    if (tx_depth == 0 && journal_enabled) {
        // Counting the dirty blocks scans every cache entry and every bitmap and inode block, which
        // cost more than the change being committed. dirty_marks bounds the count from above, so
        // the scan runs only once it could reach a threshold.
        uint64_t age = first_dirty_tick ? timer_ticks() - first_dirty_tick : 0;
        bool due = age >= VFS_J_COMMIT_TICKS;
        if (!due && dirty_marks >= VFS_J_COMMIT_META_THRESH) {
            uint32_t dm = count_dirty_meta();
            uint32_t dd = count_dirty_data();
            dirty_marks = dm + dd;
            due = dm >= VFS_J_COMMIT_META_THRESH || dd >= VFS_J_COMMIT_DATA_THRESH;
        }
        if (due) {
            vfs_disk_commit();
        }
    }
    disk_lock_release();
}

uint32_t vfs_disk_version(void)
{
    return mounted_version;
}

// ===== Allocation =====

static void flush_bitmap(uint32_t block)
{
    uint32_t idx = block / (BLOCK_SIZE * 8);
    if (idx >= sb.bitmap_blocks) {
        return;
    }
    if (!journal_enabled) {
        blk_write_block(sb.bitmap_start + idx, bitmap + (size_t)idx * BLOCK_SIZE);
        return;
    }
    bitmap_dirty[idx] = true;
    mark_dirty_tick();
}

static void flush_inode(uint32_t ino)
{
    uint32_t idx = ino / INODES_PER_BLOCK;
    if (idx >= sb.inode_blocks) {
        return;
    }
    if (!journal_enabled) {
        blk_write_block(sb.inode_start + idx, &inode_table[idx * INODES_PER_BLOCK]);
        return;
    }
    inode_dirty[idx] = true;
    mark_dirty_tick();
}

static void flush_refcnt(uint32_t b)
{
    if (!has_reflink || !refcnt_table) {
        return;
    }
    uint32_t idx = b / REFCNTS_PER_BLOCK;
    if (!journal_enabled) {
        blk_write_block(sb.refcnt_start + idx, (const uint8_t *)refcnt_table + (size_t)idx * BLOCK_SIZE);
        return;
    }
    refcnt_dirty[idx] = true;
    mark_dirty_tick();
}

static bool ref_block_inc(uint32_t b)
{
    if (!has_reflink || b < sb.data_start || b >= sb.total_blocks) {
        return false;
    }
    if (refcnt_table[b] == 0 || refcnt_table[b] == 0xffffU) {
        return false;
    }
    refcnt_table[b]++;
    flush_refcnt(b);
    return true;
}

static bool block_is_shared(uint32_t b)
{
    return has_reflink && refcnt_table && b >= sb.data_start && b < sb.total_blocks && refcnt_table[b] > 1;
}

// Allocate a block for `di` without initializing it on disk. Returns 0 if the disk is full.
static uint32_t alloc_block(struct vfs_disk_inode *di)
{
    uint32_t span = sb.total_blocks - sb.data_start;
    for (int attempt = 0; attempt < 2; attempt++) {
        for (uint32_t i = 0; i < span; i++) {
            uint32_t b = sb.data_start + (alloc_hint + i) % span;
            uint32_t byte = b / 8;
            uint8_t mask = (uint8_t)(1U << (b % 8));
            bool used = (bitmap[byte] & mask) != 0;
            bool cp_used = checkpoint_bitmap && ((checkpoint_bitmap[byte] & mask) != 0);
            if (!used && !cp_used) {
                bitmap[byte] |= mask;
                alloc_hint = b - sb.data_start + 1;
                free_blocks--;
                di->blocks++;
                if (has_reflink && refcnt_table) {
                    refcnt_table[b] = 1;
                    flush_refcnt(b);
                }
                flush_bitmap(b);
                return b;
            }
        }
        if (!journal_enabled || attempt > 0) {
            break;
        }
        if (tx_depth == 0) {
            vfs_disk_sync_all();
        } else {
            journal_checkpoint();
        }
    }
    return 0;
}

static void free_block(struct vfs_disk_inode *di, uint32_t b)
{
    if (b >= sb.data_start && b < sb.total_blocks) {
        if (di->blocks > 0) {
            di->blocks--;
        }
        if (has_reflink && refcnt_table) {
            if (refcnt_table[b] > 1) {
                refcnt_table[b]--;
                flush_refcnt(b);
                return;
            }
            refcnt_table[b] = 0;
            flush_refcnt(b);
        }
        bitmap[b / 8] &= (uint8_t)~(1U << (b % 8));
        free_blocks++;
        flush_bitmap(b);
    }
}

// ===== 64-bit Extent Tree (depth 0 = inline root, 1 = leaf blocks, 2 = index+leaf blocks) =====

static inline struct vfs_extent_root *ext_root_of(struct vfs_disk_inode *di)
{
    return (struct vfs_extent_root *)(void *)di->direct;
}

static inline const struct vfs_extent_root *ext_root_const(const struct vfs_disk_inode *di)
{
    return (const struct vfs_extent_root *)(const void *)di->direct;
}

static inline bool ext_inode(const struct vfs_disk_inode *di)
{
    return (di->ino_flags & VFS_INO_FLAG_EXTENTS) != 0;
}

static void ext_init_root(struct vfs_disk_inode *di)
{
    memset(di->direct, 0, sizeof(struct vfs_extent_root));
    struct vfs_extent_root *root = ext_root_of(di);
    root->hdr.magic = VFS_EXT_MAGIC;
    root->hdr.entries = 0;
    root->hdr.depth = 0;
    di->ino_flags |= VFS_INO_FLAG_EXTENTS;
}

static uint32_t ext_leaf_lookup(const struct vfs_extent *arr, uint16_t count, uint32_t lbn)
{
    for (uint16_t i = 0; i < count; i++) {
        uint32_t start = arr[i].logical;
        uint32_t len = arr[i].length;
        if (lbn >= start && lbn - start < len) {
            uint64_t pbn = arr[i].physical + (uint64_t)(lbn - start);
            if (pbn >= sb.data_start && pbn < sb.total_blocks) {
                return (uint32_t)pbn;
            }
            return 0;
        }
        if (start > lbn) {
            break;
        }
    }
    return 0;
}

static uint32_t ext_idx_lookup(const struct vfs_extent_idx *arr, uint16_t count, uint32_t lbn)
{
    if (count == 0) {
        return 0;
    }
    int pick = -1;
    for (uint16_t i = 0; i < count; i++) {
        if (arr[i].logical <= lbn) {
            pick = (int)i;
        } else {
            break;
        }
    }
    if (pick < 0) {
        return 0;
    }
    uint64_t child = arr[pick].leaf_blk;
    if (child < sb.data_start || child >= sb.total_blocks) {
        return 0;
    }
    return (uint32_t)child;
}

static uint32_t ext_map_read(const struct vfs_disk_inode *di, uint64_t lbn64)
{
    if (lbn64 > 0xffffffffULL) {
        return 0;
    }
    uint32_t lbn = (uint32_t)lbn64;
    const struct vfs_extent_root *root = ext_root_const(di);
    if (root->hdr.magic != VFS_EXT_MAGIC || root->hdr.entries == 0) {
        return 0;
    }
    if (root->hdr.depth == 0) {
        return ext_leaf_lookup(root->ext, root->hdr.entries, lbn);
    }
    uint32_t blk = ext_idx_lookup(root->idx, root->hdr.entries, lbn);
    uint16_t depth = root->hdr.depth;
    while (blk != 0 && depth > 0) {
        const uint8_t *raw = cache_get_meta(blk);
        if (!raw) {
            return 0;
        }
        const struct vfs_extent_hdr *hdr = (const struct vfs_extent_hdr *)(const void *)raw;
        if (hdr->magic != VFS_EXT_MAGIC) {
            return 0;
        }
        if (hdr->depth == 0) {
            uint16_t cnt = hdr->entries <= VFS_EXT_BLOCK_MAX ? hdr->entries : VFS_EXT_BLOCK_MAX;
            return ext_leaf_lookup((const struct vfs_extent *)(const void *)(raw + sizeof(*hdr)), cnt, lbn);
        }
        uint16_t cnt = hdr->entries <= VFS_EXT_BLOCK_MAX ? hdr->entries : VFS_EXT_BLOCK_MAX;
        blk = ext_idx_lookup((const struct vfs_extent_idx *)(const void *)(raw + sizeof(*hdr)), cnt, lbn);
        depth = hdr->depth;
    }
    return 0;
}

// Insert (or replace overlapping range) inside a sorted leaf extent array.
// Returns 0 on success, -ENOSPC if capacity would be exceeded.
static int ext_leaf_insert(struct vfs_extent *arr, uint16_t *count_io, uint16_t max_entries,
                           uint32_t logical, uint32_t length, uint64_t physical)
{
    uint16_t count = *count_io;
    uint32_t end = logical + length;

    // 1. Handle existing overlapping extents (e.g. CoW break of 1 block inside a multi-block run).
    for (uint16_t i = 0; i < count; i++) {
        uint32_t es = arr[i].logical;
        uint32_t el = arr[i].length;
        uint32_t ee = es + el;
        if (ee <= logical) {
            continue;
        }
        if (es >= end) {
            break;
        }
        uint64_t ep = arr[i].physical;
        if (es < logical && ee > end) {
            // Split into left + new + right
            if (count + 2 > max_entries) {
                return -ENOSPC;
            }
            for (int j = (int)count - 1; j > (int)i; j--) {
                arr[j + 2] = arr[j];
            }
            arr[i].length = logical - es;
            arr[i + 1].logical = logical;
            arr[i + 1].length = length;
            arr[i + 1].physical = physical;
            arr[i + 2].logical = end;
            arr[i + 2].length = ee - end;
            arr[i + 2].physical = ep + (uint64_t)(end - es);
            *count_io = (uint16_t)(count + 2);
            return 0;
        }
        if (es < logical && ee <= end) {
            arr[i].length = logical - es;
            continue;
        }
        if (es >= logical && ee > end) {
            arr[i].logical = end;
            arr[i].length = ee - end;
            arr[i].physical = ep + (uint64_t)(end - es);
            break;
        }
        // Fully covered by new extent: remove existing entry.
        for (uint16_t j = i; j + 1 < count; j++) {
            arr[j] = arr[j + 1];
        }
        count--;
        i--;
    }

    // 2. Find sorted insertion point.
    uint16_t pos = 0;
    while (pos < count && arr[pos].logical < logical) {
        pos++;
    }

    // 3. Try coalescing with previous and/or next extent.
    bool merged_prev = false;
    if (pos > 0) {
        struct vfs_extent *p = &arr[pos - 1];
        if (p->logical + p->length == logical && p->physical + p->length == physical) {
            p->length += length;
            merged_prev = true;
        }
    }
    if (pos < count) {
        struct vfs_extent *nx = &arr[pos];
        if (logical + length == nx->logical && physical + length == nx->physical) {
            if (merged_prev) {
                arr[pos - 1].length += nx->length;
                for (uint16_t j = pos; j + 1 < count; j++) {
                    arr[j] = arr[j + 1];
                }
                count--;
                *count_io = count;
                return 0;
            }
            nx->logical = logical;
            nx->physical = physical;
            nx->length += length;
            *count_io = count;
            return 0;
        }
    }
    if (merged_prev) {
        *count_io = count;
        return 0;
    }

    if (count >= max_entries) {
        return -ENOSPC;
    }
    for (int j = (int)count; j > (int)pos; j--) {
        arr[j] = arr[j - 1];
    }
    arr[pos].logical = logical;
    arr[pos].length = length;
    arr[pos].physical = physical;
    *count_io = (uint16_t)(count + 1);
    return 0;
}

static int ext_idx_insert_arr(struct vfs_extent_idx *arr, uint16_t *count_io, uint16_t max_entries,
                              uint32_t logical, uint64_t child_blk)
{
    uint16_t count = *count_io;
    if (count >= max_entries) {
        return -ENOSPC;
    }
    uint16_t pos = 0;
    while (pos < count && arr[pos].logical < logical) {
        pos++;
    }
    for (int j = (int)count; j > (int)pos; j--) {
        arr[j] = arr[j - 1];
    }
    arr[pos].logical = logical;
    arr[pos].reserved = 0;
    arr[pos].leaf_blk = child_blk;
    *count_io = (uint16_t)(count + 1);
    return 0;
}

static int ext_grow_root(struct vfs_disk_inode *di)
{
    struct vfs_extent_root *root = ext_root_of(di);
    uint32_t new_blk = alloc_block(di);
    if (new_blk == 0) {
        return -ENOSPC;
    }
    memset(ext_scratch, 0, BLOCK_SIZE);
    struct vfs_extent_hdr *hdr = (struct vfs_extent_hdr *)(void *)ext_scratch;
    hdr->magic = VFS_EXT_MAGIC;
    hdr->entries = root->hdr.entries;
    hdr->depth = root->hdr.depth;
    uint32_t first_log = 0;
    if (root->hdr.depth == 0) {
        memcpy(ext_scratch + sizeof(*hdr), root->ext, root->hdr.entries * sizeof(struct vfs_extent));
        first_log = root->hdr.entries ? root->ext[0].logical : 0;
    } else {
        memcpy(ext_scratch + sizeof(*hdr), root->idx, root->hdr.entries * sizeof(struct vfs_extent_idx));
        first_log = root->hdr.entries ? root->idx[0].logical : 0;
    }
    if (!write_meta_block(new_blk, ext_scratch)) {
        free_block(di, new_blk);
        return -EIO;
    }
    uint16_t new_depth = (uint16_t)(root->hdr.depth + 1);
    memset(root, 0, sizeof(*root));
    root->hdr.magic = VFS_EXT_MAGIC;
    root->hdr.entries = 1;
    root->hdr.depth = new_depth;
    root->idx[0].logical = first_log;
    root->idx[0].reserved = 0;
    root->idx[0].leaf_blk = new_blk;
    return 0;
}

// Split a full extent leaf block `blk` in half; returns new right sibling in `*out_right` and
// its first logical block in `*out_split_log`.
static int ext_split_leaf_block(struct vfs_disk_inode *di, uint32_t blk,
                                uint32_t *out_right, uint32_t *out_split_log)
{
    uint8_t *left_copy = (uint8_t *)kmalloc(BLOCK_SIZE);
    uint8_t *right_copy = (uint8_t *)kmalloc(BLOCK_SIZE);
    if (!left_copy || !right_copy) {
        kfree(left_copy);
        kfree(right_copy);
        return -ENOMEM;
    }
    const uint8_t *raw = cache_get_meta(blk);
    if (!raw) {
        kfree(left_copy);
        kfree(right_copy);
        return -EIO;
    }
    memcpy(left_copy, raw, BLOCK_SIZE);
    struct vfs_extent_hdr *lh = (struct vfs_extent_hdr *)(void *)left_copy;
    struct vfs_extent *la = (struct vfs_extent *)(void *)(left_copy + sizeof(*lh));
    uint16_t mid = (uint16_t)(lh->entries / 2);
    uint16_t rcnt = (uint16_t)(lh->entries - mid);

    memset(right_copy, 0, BLOCK_SIZE);
    struct vfs_extent_hdr *rh = (struct vfs_extent_hdr *)(void *)right_copy;
    struct vfs_extent *ra = (struct vfs_extent *)(void *)(right_copy + sizeof(*rh));
    rh->magic = VFS_EXT_MAGIC;
    rh->depth = 0;
    rh->entries = rcnt;
    memcpy(ra, &la[mid], rcnt * sizeof(struct vfs_extent));
    lh->entries = mid;

    uint32_t rblk = alloc_block(di);
    if (rblk == 0) {
        kfree(left_copy);
        kfree(right_copy);
        return -ENOSPC;
    }
    bool ok = write_meta_block(blk, left_copy) && write_meta_block(rblk, right_copy);
    *out_split_log = ra[0].logical;
    *out_right = rblk;
    kfree(left_copy);
    kfree(right_copy);
    if (!ok) {
        free_block(di, rblk);
        return -EIO;
    }
    return 0;
}

static int ext_set_range(struct vfs_disk_inode *di, uint32_t logical, uint32_t length, uint64_t physical)
{
    if (length == 0) {
        return 0;
    }
    struct vfs_extent_root *root = ext_root_of(di);
    if (root->hdr.magic != VFS_EXT_MAGIC) {
        ext_init_root(di);
    }

    for (int retry = 0; retry < 8; retry++) {
        if (root->hdr.depth == 0) {
            int rc = ext_leaf_insert(root->ext, &root->hdr.entries, VFS_EXT_INLINE_MAX,
                                     logical, length, physical);
            if (rc == 0) {
                return 0;
            }
            if ((rc = ext_grow_root(di)) != 0) {
                return rc;
            }
            continue;
        }

        if (root->hdr.depth == 1) {
            int pick = 0;
            for (uint16_t i = 0; i < root->hdr.entries; i++) {
                if (root->idx[i].logical <= logical) {
                    pick = (int)i;
                } else {
                    break;
                }
            }
            uint32_t leaf_blk = (uint32_t)root->idx[pick].leaf_blk;
            uint8_t *raw = cache_get_meta(leaf_blk);
            if (!raw) {
                return -EIO;
            }
            memcpy(ext_scratch, raw, BLOCK_SIZE);
            struct vfs_extent_hdr *lh = (struct vfs_extent_hdr *)(void *)ext_scratch;
            struct vfs_extent *la = (struct vfs_extent *)(void *)(ext_scratch + sizeof(*lh));
            int rc = ext_leaf_insert(la, &lh->entries, VFS_EXT_BLOCK_MAX, logical, length, physical);
            if (rc == 0) {
                if (lh->entries > 0 && la[0].logical < root->idx[pick].logical) {
                    root->idx[pick].logical = la[0].logical;
                }
                return write_meta_block(leaf_blk, ext_scratch) ? 0 : -EIO;
            }
            if (root->hdr.entries >= VFS_EXT_INLINE_MAX) {
                if ((rc = ext_grow_root(di)) != 0) {
                    return rc;
                }
                continue;
            }
            uint32_t rblk = 0, split_log = 0;
            if ((rc = ext_split_leaf_block(di, leaf_blk, &rblk, &split_log)) != 0) {
                return rc;
            }
            ext_idx_insert_arr(root->idx, &root->hdr.entries, VFS_EXT_INLINE_MAX, split_log, rblk);
            continue;
        }

        if (root->hdr.depth == 2) {
            int ipick = 0;
            for (uint16_t i = 0; i < root->hdr.entries; i++) {
                if (root->idx[i].logical <= logical) {
                    ipick = (int)i;
                } else {
                    break;
                }
            }
            uint32_t idx_blk = (uint32_t)root->idx[ipick].leaf_blk;
            uint8_t *idx_copy = (uint8_t *)kmalloc(BLOCK_SIZE);
            if (!idx_copy) {
                return -ENOMEM;
            }
            uint8_t *iraw = cache_get_meta(idx_blk);
            if (!iraw) {
                kfree(idx_copy);
                return -EIO;
            }
            memcpy(idx_copy, iraw, BLOCK_SIZE);
            struct vfs_extent_hdr *ih = (struct vfs_extent_hdr *)(void *)idx_copy;
            struct vfs_extent_idx *ia = (struct vfs_extent_idx *)(void *)(idx_copy + sizeof(*ih));

            int lpick = 0;
            for (uint16_t i = 0; i < ih->entries; i++) {
                if (ia[i].logical <= logical) {
                    lpick = (int)i;
                } else {
                    break;
                }
            }
            uint32_t leaf_blk = (uint32_t)ia[lpick].leaf_blk;
            uint8_t *lraw = cache_get_meta(leaf_blk);
            if (!lraw) {
                kfree(idx_copy);
                return -EIO;
            }
            memcpy(ext_scratch, lraw, BLOCK_SIZE);
            struct vfs_extent_hdr *lh = (struct vfs_extent_hdr *)(void *)ext_scratch;
            struct vfs_extent *la = (struct vfs_extent *)(void *)(ext_scratch + sizeof(*lh));
            int rc = ext_leaf_insert(la, &lh->entries, VFS_EXT_BLOCK_MAX, logical, length, physical);
            if (rc == 0) {
                bool ok = write_meta_block(leaf_blk, ext_scratch);
                if (ok && lh->entries > 0 && la[0].logical < ia[lpick].logical) {
                    ia[lpick].logical = la[0].logical;
                    ok = write_meta_block(idx_blk, idx_copy);
                    if (ok && ia[0].logical < root->idx[ipick].logical) {
                        root->idx[ipick].logical = ia[0].logical;
                    }
                }
                kfree(idx_copy);
                return ok ? 0 : -EIO;
            }
            if (ih->entries >= VFS_EXT_BLOCK_MAX) {
                kfree(idx_copy);
                return -ENOSPC;
            }
            uint32_t rblk = 0, split_log = 0;
            rc = ext_split_leaf_block(di, leaf_blk, &rblk, &split_log);
            if (rc == 0) {
                ext_idx_insert_arr(ia, &ih->entries, VFS_EXT_BLOCK_MAX, split_log, rblk);
                if (!write_meta_block(idx_blk, idx_copy)) {
                    rc = -EIO;
                }
            }
            kfree(idx_copy);
            if (rc != 0) {
                return rc;
            }
            continue;
        }
        return -EIO;
    }
    return -ENOSPC;
}

static uint32_t ext_free_leaf_arr(struct vfs_disk_inode *di, struct vfs_extent *arr,
                                  uint16_t *count_io, uint32_t keep)
{
    uint16_t count = *count_io;
    uint16_t out = 0;
    for (uint16_t i = 0; i < count; i++) {
        uint32_t es = arr[i].logical;
        uint32_t el = arr[i].length;
        uint32_t ee = es + el;
        uint64_t ep = arr[i].physical;
        if (ee <= keep) {
            arr[out++] = arr[i];
            continue;
        }
        uint32_t drop_from = es < keep ? keep : es;
        uint32_t drop_len = ee - drop_from;
        for (uint32_t k = 0; k < drop_len; k++) {
            uint64_t pbn = ep + (uint64_t)(drop_from - es) + k;
            if (pbn >= sb.data_start && pbn < sb.total_blocks) {
                free_block(di, (uint32_t)pbn);
            }
        }
        if (es < keep) {
            arr[out] = arr[i];
            arr[out].length = keep - es;
            out++;
        }
    }
    *count_io = out;
    return out;
}

static uint32_t ext_free_node(struct vfs_disk_inode *di, uint32_t blk, uint32_t keep)
{
    uint8_t *copy = (uint8_t *)kmalloc(BLOCK_SIZE);
    if (!copy) {
        return blk;
    }
    uint8_t *raw = cache_get_meta(blk);
    if (!raw) {
        kfree(copy);
        return blk;
    }
    memcpy(copy, raw, BLOCK_SIZE);
    struct vfs_extent_hdr *hdr = (struct vfs_extent_hdr *)(void *)copy;
    if (hdr->magic != VFS_EXT_MAGIC) {
        kfree(copy);
        return blk;
    }
    if (hdr->depth == 0) {
        uint32_t left = ext_free_leaf_arr(di, (struct vfs_extent *)(void *)(copy + sizeof(*hdr)),
                                          &hdr->entries, keep);
        if (left == 0) {
            free_block(di, blk);
            kfree(copy);
            return 0;
        }
        write_meta_block(blk, copy);
        kfree(copy);
        return blk;
    }
    struct vfs_extent_idx *ia = (struct vfs_extent_idx *)(void *)(copy + sizeof(*hdr));
    uint16_t out = 0;
    for (uint16_t i = 0; i < hdr->entries; i++) {
        uint32_t child = ext_free_node(di, (uint32_t)ia[i].leaf_blk, keep);
        if (child != 0) {
            ia[out] = ia[i];
            ia[out].leaf_blk = child;
            out++;
        }
    }
    hdr->entries = out;
    if (out == 0) {
        free_block(di, blk);
        kfree(copy);
        return 0;
    }
    write_meta_block(blk, copy);
    kfree(copy);
    return blk;
}

static void ext_free_from(struct vfs_disk_inode *di, uint64_t keep64)
{
    uint32_t keep = keep64 > 0xffffffffULL ? 0xffffffffU : (uint32_t)keep64;
    struct vfs_extent_root *root = ext_root_of(di);
    if (root->hdr.magic != VFS_EXT_MAGIC) {
        return;
    }
    if (root->hdr.depth == 0) {
        ext_free_leaf_arr(di, root->ext, &root->hdr.entries, keep);
        return;
    }
    uint16_t out = 0;
    for (uint16_t i = 0; i < root->hdr.entries; i++) {
        uint32_t child = ext_free_node(di, (uint32_t)root->idx[i].leaf_blk, keep);
        if (child != 0) {
            root->idx[out] = root->idx[i];
            root->idx[out].leaf_blk = child;
            out++;
        }
    }
    root->hdr.entries = out;
    if (out == 0 || keep == 0) {
        root->hdr.depth = 0;
        root->hdr.entries = 0;
    }
}

typedef int (*ext_visit_fn)(uint32_t logical, uint32_t length, uint64_t physical, void *ctx);

static int ext_walk_node(uint32_t blk, ext_visit_fn fn, void *ctx)
{
    uint8_t *copy = (uint8_t *)kmalloc(BLOCK_SIZE);
    if (!copy) {
        return -ENOMEM;
    }
    const uint8_t *raw = cache_get_meta(blk);
    if (!raw) {
        kfree(copy);
        return -EIO;
    }
    memcpy(copy, raw, BLOCK_SIZE);
    const struct vfs_extent_hdr *hdr = (const struct vfs_extent_hdr *)(const void *)copy;
    if (hdr->magic != VFS_EXT_MAGIC) {
        kfree(copy);
        return -EIO;
    }
    int err = 0;
    if (hdr->depth == 0) {
        const struct vfs_extent *la = (const struct vfs_extent *)(const void *)(copy + sizeof(*hdr));
        for (uint16_t i = 0; i < hdr->entries && err == 0; i++) {
            err = fn(la[i].logical, la[i].length, la[i].physical, ctx);
        }
    } else {
        const struct vfs_extent_idx *ia = (const struct vfs_extent_idx *)(const void *)(copy + sizeof(*hdr));
        for (uint16_t i = 0; i < hdr->entries && err == 0; i++) {
            err = ext_walk_node((uint32_t)ia[i].leaf_blk, fn, ctx);
        }
    }
    kfree(copy);
    return err;
}

static int ext_for_each(const struct vfs_disk_inode *di, ext_visit_fn fn, void *ctx)
{
    const struct vfs_extent_root *root = ext_root_const(di);
    if (root->hdr.magic != VFS_EXT_MAGIC || root->hdr.entries == 0) {
        return 0;
    }
    if (root->hdr.depth == 0) {
        for (uint16_t i = 0; i < root->hdr.entries; i++) {
            int err = fn(root->ext[i].logical, root->ext[i].length, root->ext[i].physical, ctx);
            if (err != 0) {
                return err;
            }
        }
        return 0;
    }
    for (uint16_t i = 0; i < root->hdr.entries; i++) {
        int err = ext_walk_node((uint32_t)root->idx[i].leaf_blk, fn, ctx);
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

static int cow_break_block(struct vfs_disk_inode *di, uint64_t lbn, uint32_t old_blk, uint32_t *out_blk)
{
    const uint8_t *old_data = cache_get(old_blk, true);
    if (!old_data) {
        return -EIO;
    }
    memcpy(cow_scratch, old_data, BLOCK_SIZE);

    uint32_t nb = alloc_block(di);
    if (nb == 0) {
        return -ENOSPC;
    }
    uint8_t *new_data = cache_get(nb, false);
    if (!new_data) {
        free_block(di, nb);
        return -EIO;
    }
    memcpy(new_data, cow_scratch, BLOCK_SIZE);
    if (!write_data_block(nb, new_data)) {
        free_block(di, nb);
        return -EIO;
    }
    int err = ext_set_range(di, (uint32_t)lbn, 1, (uint64_t)nb);
    if (err != 0) {
        free_block(di, nb);
        return err;
    }
    free_block(di, old_blk);
    *out_blk = nb;
    return 0;
}

// Read pointer `idx` of the pointer block `*table`. With `create`, allocate the table and the
// target as needed; `*fresh` is then set if the target block has no valid contents yet.
static uint32_t table_entry(struct vfs_disk_inode *di, uint32_t *table, uint32_t idx, bool create,
                            bool *fresh)
{
    if (*table == 0) {
        if (!create || (*table = alloc_block(di)) == 0) {
            return 0;
        }
        uint8_t *t = cache_get(*table, false);
        if (!t) {
            free_block(di, *table);
            *table = 0;
            return 0;
        }
        memset(t, 0, BLOCK_SIZE);
        write_meta_block(*table, t);
    }
    uint32_t *ptrs = (uint32_t *)(void *)cache_get_meta(*table);
    if (!ptrs) {
        return 0;
    }
    uint32_t block = ptrs[idx];
    if (block == 0 && create && (block = alloc_block(di)) != 0) {
        ptrs[idx] = block;
        write_meta_block(*table, ptrs);
        *fresh = true;
    }
    return block;
}

// Map a file block to a disk block (0 for a hole, or if allocation failed).
static uint32_t map_block(struct vfs_disk_inode *di, uint64_t lbn, bool create, bool *fresh)
{
    if (ext_inode(di)) {
        uint32_t b = ext_map_read(di, lbn);
        if (b != 0 || !create || lbn > 0xffffffffULL) {
            return b;
        }
        b = alloc_block(di);
        if (b == 0) {
            return 0;
        }
        if (ext_set_range(di, (uint32_t)lbn, 1, (uint64_t)b) != 0) {
            free_block(di, b);
            return 0;
        }
        if (fresh) {
            *fresh = true;
        }
        return b;
    }
    if (lbn < VFS_DISK_DIRECT_BLOCKS) {
        if (di->direct[lbn] == 0 && create && (di->direct[lbn] = alloc_block(di)) != 0) {
            *fresh = true;
        }
        return di->direct[lbn];
    }
    if (lbn < DIND_BASE) {
        uint32_t table = di->indirect;
        uint32_t block = table_entry(di, &table, (uint32_t)(lbn - VFS_DISK_DIRECT_BLOCKS), create, fresh);
        di->indirect = table;
        return block;
    }
    lbn -= DIND_BASE;
    uint32_t outer = di->double_indirect;
    bool new_inner = false;
    uint32_t inner = table_entry(di, &outer, (uint32_t)(lbn / PTRS_PER_BLOCK), create, &new_inner);
    di->double_indirect = outer;
    if (inner == 0) {
        return 0;
    }
    if (new_inner) {
        uint8_t *t = cache_get(inner, false);
        if (!t) {
            return 0;
        }
        memset(t, 0, BLOCK_SIZE);
        write_meta_block(inner, t);
    }
    return table_entry(di, &inner, (uint32_t)(lbn % PTRS_PER_BLOCK), create, fresh);
}

// Free the entries of pointer block `table` from index `from` on, then the table itself if that
// leaves it empty. `depth` is 1 for an indirect block, 2 for a double-indirect one.
static uint32_t free_table(struct vfs_disk_inode *di, uint32_t table, uint64_t from, int depth)
{
    uint64_t span = depth == 1 ? 1 : PTRS_PER_BLOCK;
    if (table == 0 || from >= span * PTRS_PER_BLOCK) {
        return table;
    }
    uint8_t *copy = (uint8_t *)kmalloc(BLOCK_SIZE); // Recursion reuses the cache
    if (!copy) {
        return table;
    }
    uint8_t *cached = cache_get_meta(table);
    if (!cached) {
        kfree(copy);
        return table;
    }
    memcpy(copy, cached, BLOCK_SIZE);
    uint32_t *ptrs = (uint32_t *)(void *)copy;
    for (uint64_t i = from / span; i < PTRS_PER_BLOCK; i++) {
        if (ptrs[i] == 0) {
            continue;
        }
        if (depth == 2) {
            uint64_t start = i * span;
            ptrs[i] = free_table(di, ptrs[i], from > start ? from - start : 0, 1);
        } else {
            free_block(di, ptrs[i]);
            ptrs[i] = 0;
        }
    }
    if (from == 0) {
        free_block(di, table);
        table = 0;
    } else {
        write_meta_block(table, copy);
    }
    kfree(copy);
    return table;
}

static void free_blocks_from(struct vfs_disk_inode *di, uint64_t keep)
{
    if (ext_inode(di)) {
        ext_free_from(di, keep);
        return;
    }
    for (uint64_t i = keep; i < VFS_DISK_DIRECT_BLOCKS; i++) {
        if (di->direct[i]) {
            free_block(di, di->direct[i]);
            di->direct[i] = 0;
        }
    }
    di->indirect = free_table(di, di->indirect,
                              keep > VFS_DISK_DIRECT_BLOCKS ? keep - VFS_DISK_DIRECT_BLOCKS : 0, 1);
    di->double_indirect = free_table(di, di->double_indirect, keep > DIND_BASE ? keep - DIND_BASE : 0, 2);
}

// ===== Inodes =====

static struct vfs_disk_inode *inode_of(const struct vnode *vn)
{
    return &inode_table[vn->ino];
}

static void disk_sync(struct vnode *vn)
{
    disk_lock_acquire();
    struct vfs_disk_inode *di = inode_of(vn);
    di->mode = (uint16_t)vn->mode;
    di->nlink = vn->nlink > 0xffffU ? 0xffffU : (uint16_t)vn->nlink;
    di->uid = vn->uid;
    di->gid = vn->gid;
    di->size = vn->size;
    di->atime = vn->atime;
    di->mtime = vn->mtime;
    di->ctime = vn->ctime;
    di->rdev = (uint32_t)vn->rdev; // Device nodes: the device number
    flush_inode((uint32_t)vn->ino);
    disk_lock_release();
}

static struct vnode *get_vnode(uint32_t ino)
{
    if (ino == 0 || ino >= sb.inode_count || inode_table[ino].mode == 0) {
        return NULL;
    }
    if (vnode_table[ino]) {
        return vnode_table[ino];
    }
    const struct vfs_disk_inode *di = &inode_table[ino];
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    if (!vn) {
        return NULL;
    }
    vnode_init(vn, di->mode);
    vn->dev = DEV_DISK;
    vn->ino = ino;
    vn->nlink = di->nlink;
    vn->uid = di->uid;
    vn->gid = di->gid;
    vn->size = di->size;
    vn->atime = di->atime;
    vn->mtime = di->mtime;
    vn->ctime = di->ctime;
    vn->rdev = vn->type == VNODE_CHARDEV ? di->rdev : 0;
    if (vn->type == VNODE_DIR) {
        vn->ops = &disk_dir_ops;
    } else if (vn->type == VNODE_SYMLINK) {
        vn->ops = &disk_symlink_ops;
    } else {
        vn->ops = &disk_file_ops;
    }
    vnode_table[ino] = vn;
    return vn;
}

static struct vnode *disk_alloc(struct vnode *dir, uint32_t mode)
{
    (void)dir;
    disk_lock_acquire();
    struct vnode *vn = NULL;
    for (uint32_t ino = VFS_DISK_ROOT_INO + 1; ino < sb.inode_count; ino++) {
        if (inode_table[ino].mode == 0) {
            memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
            inode_table[ino].mode = (uint16_t)mode;
            if (has_extents && (mode & S_IFMT) == S_IFREG) {
                ext_init_root(&inode_table[ino]);
            }
            flush_inode(ino);
            vn = get_vnode(ino);
            if (!vn) {
                inode_table[ino].mode = 0;
                flush_inode(ino);
                break;
            }
            vn->atime = vn->mtime = vn->ctime = realtime_ns();
            break;
        }
    }
    disk_lock_release();
    return vn;
}

// The last reference to a deleted inode is gone: reclaim its storage.
static void disk_release(struct vnode *vn)
{
    vfs_disk_tx_begin();
    uint32_t ino = (uint32_t)vn->ino;
    free_blocks_from(&inode_table[ino], 0);
    memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
    flush_inode(ino);
    vnode_table[ino] = NULL;
    kfree(vn);
    vfs_disk_tx_end();
}

static void disk_statfs(struct vnode *vn, struct linux_statfs *st)
{
    (void)vn;
    disk_lock_acquire();
    st->f_type = sb.magic;
    st->f_blocks = sb.total_blocks - sb.data_start;
    st->f_bfree = st->f_bavail = free_blocks;
    st->f_files = sb.inode_count - 1;
    for (uint32_t ino = 1; ino < sb.inode_count; ino++) {
        st->f_ffree += inode_table[ino].mode == 0;
    }
    disk_lock_release();
}

// ===== File data =====

static ssize_t disk_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
    if (offset >= vn->size) {
        return 0;
    }
    if (len > vn->size - offset) {
        len = vn->size - offset;
    }
    disk_lock_acquire();
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        size_t off = (offset + done) % BLOCK_SIZE;
        size_t chunk = BLOCK_SIZE - off < len - done ? BLOCK_SIZE - off : len - done;
        uint32_t block = map_block(inode_of(vn), (offset + done) / BLOCK_SIZE, false, NULL);
        const uint8_t *src = block ? cache_get(block, true) : NULL;
        if (src) {
            memcpy(dst + done, src + off, chunk);
        } else if (block == 0) {
            memset(dst + done, 0, chunk);
        } else {
            disk_lock_release();
            return done > 0 ? (ssize_t)done : -EIO;
        }
        done += chunk;
    }
    disk_lock_release();
    return (ssize_t)done;
}

// The caller syncs the inode, whose block pointers may have changed.
static ssize_t disk_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)flags;
    if (offset >= MAX_FILE_SIZE || len > MAX_FILE_SIZE - offset) {
        return -EFBIG;
    }
    disk_lock_acquire();
    const uint8_t *src = (const uint8_t *)buf;
    bool is_dir = (vn->type == VNODE_DIR);
    size_t done = 0;
    ssize_t err = 0;
    while (done < len) {
        size_t off = (offset + done) % BLOCK_SIZE;
        size_t chunk = BLOCK_SIZE - off < len - done ? BLOCK_SIZE - off : len - done;
        bool fresh = false;
        uint32_t block = map_block(inode_of(vn), (offset + done) / BLOCK_SIZE, true, &fresh);
        if (block == 0) {
            err = -ENOSPC;
            break;
        }
        if (!is_dir && !fresh && block_is_shared(block)) {
            int cerr = cow_break_block(inode_of(vn), (offset + done) / BLOCK_SIZE, block, &block);
            if (cerr != 0) {
                err = cerr;
                break;
            }
        }
        uint8_t *data = cache_get(block, !fresh && chunk != BLOCK_SIZE);
        if (!data) {
            err = -EIO;
            break;
        }
        if (fresh) {
            memset(data, 0, BLOCK_SIZE);
        }
        memcpy(data + off, src + done, chunk);
        bool ok = is_dir ? write_meta_block(block, data) : write_data_block(block, data);
        if (!ok) {
            err = -EIO;
            break;
        }
        done += chunk;
    }
    if (offset + done > vn->size) {
        vn->size = offset + done;
    }
    struct vfs_disk_inode *di = inode_of(vn);
    di->size = vn->size;
    flush_inode((uint32_t)vn->ino);
    disk_lock_release();
    return done > 0 ? (ssize_t)done : err;
}

static int disk_truncate(struct vnode *vn, size_t new_size)
{
    if (new_size > MAX_FILE_SIZE) {
        return -EFBIG;
    }
    disk_lock_acquire();
    if (new_size < vn->size) {
        // Clear the tail of the last kept block so that growing again reads zeros.
        size_t off = new_size % BLOCK_SIZE;
        uint32_t block = off ? map_block(inode_of(vn), new_size / BLOCK_SIZE, false, NULL) : 0;
        if (block && vn->type != VNODE_DIR && block_is_shared(block)) {
            if (cow_break_block(inode_of(vn), new_size / BLOCK_SIZE, block, &block) != 0) {
                disk_lock_release();
                return -ENOSPC;
            }
        }
        uint8_t *data = block ? cache_get(block, true) : NULL;
        if (data) {
            memset(data + off, 0, BLOCK_SIZE - off);
            if (vn->type == VNODE_DIR) {
                write_meta_block(block, data);
            } else {
                write_data_block(block, data);
            }
        }
        free_blocks_from(inode_of(vn), (new_size + BLOCK_SIZE - 1) / BLOCK_SIZE);
    }
    vn->size = new_size;
    inode_of(vn)->size = new_size;
    flush_inode((uint32_t)vn->ino);
    disk_lock_release();
    return 0;
}

// ===== Directories =====

static size_t name_length(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static bool name_equals(const struct vfs_disk_dirent *de, const char *name, size_t len)
{
    if (de->ino == 0 || de->name_len != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (de->name[i] != name[i]) {
            return false;
        }
    }
    return true;
}

// Cached contents of a directory block; its disk block number is returned in `*out_block`.
static uint8_t *dir_block(struct vnode *dir, size_t pos, uint32_t *out_block)
{
    *out_block = map_block(inode_of(dir), pos / BLOCK_SIZE, false, NULL);
    return *out_block ? cache_get_meta(*out_block) : NULL;
}

static struct vfs_disk_dirent *entry_at(uint8_t *data, size_t off)
{
    struct vfs_disk_dirent *de = (struct vfs_disk_dirent *)(void *)(data + off);
    // Stop at corrupted records rather than looping or running past the block.
    return de->rec_len >= sizeof(*de) && off + de->rec_len <= BLOCK_SIZE ? de : NULL;
}

// Find `name`. `*prev` receives the preceding record in the same block, if any.
static struct vfs_disk_dirent *dir_find(struct vnode *dir, const char *name, uint32_t *block,
                                        uint8_t **data, struct vfs_disk_dirent **prev)
{
    size_t len = name_length(name);
    for (size_t base = 0; base < dir->size; base += BLOCK_SIZE) {
        *data = dir_block(dir, base, block);
        *prev = NULL;
        struct vfs_disk_dirent *de;
        for (size_t off = 0; *data && off < BLOCK_SIZE && (de = entry_at(*data, off)); off += de->rec_len) {
            if (name_equals(de, name, len)) {
                return de;
            }
            *prev = de;
        }
    }
    return NULL;
}

static struct vnode *disk_lookup(struct vnode *dir, const char *name)
{
    disk_lock_acquire();
    uint32_t block;
    uint8_t *data;
    struct vfs_disk_dirent *prev;
    struct vfs_disk_dirent *de = dir_find(dir, name, &block, &data, &prev);
    struct vnode *vn = de ? get_vnode(de->ino) : NULL;
    disk_lock_release();
    return vn;
}

static void fill_entry(struct vfs_disk_dirent *de, uint32_t ino, const char *name, size_t len)
{
    de->ino = ino;
    de->name_len = (uint8_t)len;
    de->reserved = 0;
    memcpy(de->name, name, len);
}

static int disk_add(struct vnode *dir, const char *name, struct vnode *vn)
{
    disk_lock_acquire();
    size_t len = name_length(name);
    size_t need = VFS_DISK_DIRENT_SIZE(len);
    for (size_t base = 0; base < dir->size; base += BLOCK_SIZE) {
        uint32_t block;
        uint8_t *data = dir_block(dir, base, &block);
        struct vfs_disk_dirent *de;
        for (size_t off = 0; data && off < BLOCK_SIZE && (de = entry_at(data, off)); off += de->rec_len) {
            size_t used = de->ino ? VFS_DISK_DIRENT_SIZE(de->name_len) : 0;
            if (de->rec_len < used + need) {
                continue;
            }
            if (used > 0) { // Split off the slack behind this entry
                struct vfs_disk_dirent *tail = (struct vfs_disk_dirent *)(void *)(data + off + used);
                tail->rec_len = (uint16_t)(de->rec_len - used);
                de->rec_len = (uint16_t)used;
                de = tail;
            }
            fill_entry(de, (uint32_t)vn->ino, name, len);
            int r = write_meta_block(block, data) ? 0 : -EIO;
            disk_lock_release();
            return r;
        }
    }

    uint8_t *data = (uint8_t *)kzalloc(BLOCK_SIZE);
    if (!data) {
        disk_lock_release();
        return -ENOMEM;
    }
    struct vfs_disk_dirent *de = (struct vfs_disk_dirent *)(void *)data;
    de->rec_len = BLOCK_SIZE;
    fill_entry(de, (uint32_t)vn->ino, name, len);
    ssize_t n = disk_write(dir, dir->size, data, BLOCK_SIZE, 0);
    kfree(data);
    disk_lock_release();
    return n == (ssize_t)BLOCK_SIZE ? 0 : n < 0 ? (int)n : -ENOSPC;
}

static int disk_remove(struct vnode *dir, const char *name)
{
    disk_lock_acquire();
    uint32_t block;
    uint8_t *data;
    struct vfs_disk_dirent *prev;
    struct vfs_disk_dirent *de = dir_find(dir, name, &block, &data, &prev);
    if (!de) {
        disk_lock_release();
        return -ENOENT;
    }
    if (prev) {
        prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
    } else {
        de->ino = 0;
    }
    int r = write_meta_block(block, data) ? 0 : -EIO;
    disk_lock_release();
    return r;
}

static int disk_replace(struct vnode *dir, const char *name, struct vnode *vn)
{
    disk_lock_acquire();
    uint32_t block;
    uint8_t *data;
    struct vfs_disk_dirent *prev;
    struct vfs_disk_dirent *de = dir_find(dir, name, &block, &data, &prev);
    if (!de) {
        disk_lock_release();
        return -ENOENT;
    }
    de->ino = (uint32_t)vn->ino;
    int r = write_meta_block(block, data) ? 0 : -EIO;
    disk_lock_release();
    return r;
}

// Call `visit` for each entry at or after byte position `start` until it returns true.
static bool dir_iterate(struct vnode *dir, size_t start,
                        bool (*visit)(const struct vfs_disk_dirent *de, size_t next, void *arg), void *arg)
{
    for (size_t base = start - start % BLOCK_SIZE; base < dir->size; base += BLOCK_SIZE) {
        uint32_t block;
        uint8_t *data = dir_block(dir, base, &block);
        struct vfs_disk_dirent *de;
        // Records may have been merged since `start` was issued, so walk from the block start.
        for (size_t off = 0; data && off < BLOCK_SIZE && (de = entry_at(data, off)); off += de->rec_len) {
            if (base + off >= start && de->ino != 0 && visit(de, base + off + de->rec_len, arg)) {
                return true;
            }
        }
    }
    return false;
}

static bool visit_any(const struct vfs_disk_dirent *de, size_t next, void *arg)
{
    (void)de;
    (void)next;
    (void)arg;
    return true;
}

static bool disk_is_empty(struct vnode *dir)
{
    disk_lock_acquire();
    bool empty = !dir_iterate(dir, 0, visit_any, NULL);
    disk_lock_release();
    return empty;
}

struct name_query {
    uint64_t ino;
    char *name;
};

static bool visit_name(const struct vfs_disk_dirent *de, size_t next, void *arg)
{
    (void)next;
    struct name_query *q = (struct name_query *)arg;
    if (de->ino != q->ino) {
        return false;
    }
    memcpy(q->name, de->name, de->name_len);
    q->name[de->name_len] = '\0';
    return true;
}

static bool disk_name_of(struct vnode *dir, const struct vnode *child, char name[VFS_NAME_MAX + 1])
{
    if (child->dev != dir->dev) {
        return false;
    }
    disk_lock_acquire();
    struct name_query q = {.ino = child->ino, .name = name};
    bool ok = dir_iterate(dir, 0, visit_name, &q);
    disk_lock_release();
    return ok;
}

struct dents_query {
    void *buf;
    size_t len;
    size_t used;
    size_t *offset;
};

static bool visit_dents(const struct vfs_disk_dirent *de, size_t next, void *arg)
{
    struct dents_query *q = (struct dents_query *)arg;
    if (!vfs_emit_dirent(q->buf, q->len, &q->used, de->ino, (int64_t)next, inode_table[de->ino].mode,
                         de->name, de->name_len)) {
        return true;
    }
    *q->offset = next;
    return false;
}

static ssize_t disk_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    disk_lock_acquire();
    struct dents_query q = {.buf = buf, .len = len, .offset = offset};
    bool full = dir_iterate(dir, *offset, visit_dents, &q);
    disk_lock_release();
    return full && q.used == 0 ? -EINVAL : (ssize_t)q.used;
}

static const struct vnode_ops disk_file_ops = {
    .read = disk_read,
    .write = disk_write,
    .truncate = disk_truncate,
    .sync = disk_sync,
    .statfs = disk_statfs,
    .release = disk_release,
};

static const struct vnode_ops disk_symlink_ops = {
    .read = disk_read,
    .write = disk_write,
    .sync = disk_sync,
    .statfs = disk_statfs,
    .release = disk_release,
};

static const struct vnode_ops disk_dir_ops = {
    .lookup = disk_lookup,
    .alloc = disk_alloc,
    .add = disk_add,
    .remove = disk_remove,
    .replace = disk_replace,
    .is_empty = disk_is_empty,
    .name_of = disk_name_of,
    .getdents64 = disk_getdents64,
    .sync = disk_sync,
    .statfs = disk_statfs,
    .release = disk_release,
};

struct clone_ctx {
    struct vfs_disk_inode *dst;
};

static int clone_check_cb(uint32_t logical, uint32_t length, uint64_t physical, void *ctx)
{
    (void)logical;
    (void)ctx;
    if (physical < sb.data_start || physical + length > sb.total_blocks) {
        return -EIO;
    }
    for (uint32_t k = 0; k < length; k++) {
        uint32_t p = (uint32_t)(physical + k);
        if (refcnt_table[p] == 0 || refcnt_table[p] == 0xffffU) {
            return -EMLINK;
        }
    }
    return 0;
}

static int clone_insert_cb(uint32_t logical, uint32_t length, uint64_t physical, void *ctx)
{
    struct clone_ctx *cc = (struct clone_ctx *)ctx;
    int err = ext_set_range(cc->dst, logical, length, physical);
    if (err != 0) {
        return err;
    }
    for (uint32_t k = 0; k < length; k++) {
        ref_block_inc((uint32_t)(physical + k));
    }
    cc->dst->blocks += length;
    return 0;
}

int vfs_disk_clone(struct vnode *src, struct vnode *dst)
{
    vfs_disk_tx_begin();
    if (mounted_readonly) {
        vfs_disk_tx_end();
        return -EROFS;
    }
    if (!has_extents || !has_reflink || !refcnt_table) {
        vfs_disk_tx_end();
        return -EOPNOTSUPP;
    }
    struct vfs_disk_inode *sdi = inode_of(src);
    struct vfs_disk_inode *ddi = inode_of(dst);
    if (!ext_inode(sdi)) {
        vfs_disk_tx_end();
        return -EOPNOTSUPP;
    }
    int err = ext_for_each(sdi, clone_check_cb, NULL);
    if (err != 0) {
        vfs_disk_tx_end();
        return err;
    }

    free_blocks_from(ddi, 0);
    ext_init_root(ddi);
    ddi->blocks = 0;
    sdi->ino_flags |= VFS_INO_FLAG_REFLINK;
    ddi->ino_flags |= VFS_INO_FLAG_REFLINK;

    struct clone_ctx cc = {.dst = ddi};
    err = ext_for_each(sdi, clone_insert_cb, &cc);
    if (err != 0) {
        free_blocks_from(ddi, 0);
        ddi->size = 0;
        dst->size = 0;
        flush_inode((uint32_t)dst->ino);
        vfs_disk_tx_end();
        return err;
    }

    dst->size = src->size;
    ddi->size = sdi->size;
    dst->mtime = dst->ctime = realtime_ns();
    ddi->mtime = dst->mtime;
    ddi->ctime = dst->ctime;
    flush_inode((uint32_t)src->ino);
    flush_inode((uint32_t)dst->ino);
    stat_reflink_clones++;
    vfs_disk_tx_end();
    return 0;
}

// ===== Mounting & Replay =====

static bool journal_replay_on_mount(void)
{
    if (blk_read_block(sb.journal_start, j_sb_buf) != 0) {
        return false;
    }
    const struct vfs_j_super *js = (const struct vfs_j_super *)(const void *)j_sb_buf;
    uint32_t calc = crc32_update(0, j_sb_buf, 24);
    if (js->magic != VFS_J_MAGIC || js->version != VFS_J_VERSION ||
        js->ring_blocks != sb.journal_blocks - 1 || js->head >= js->ring_blocks ||
        js->crc32 != calc) {
        printf("[DISK] bad journal superblock (magic=%x ver=%u ring=%u head=%u crc=%x/%x)\n",
               js->magic, js->version, js->ring_blocks, js->head, js->crc32, calc);
        return false;
    }

    j_ring_base = sb.journal_start + 1;
    j_ring_blocks = js->ring_blocks;
    uint32_t slot = js->head;
    uint64_t seq = js->start_seq;

    uint64_t replayed_tx = 0;
    uint64_t replayed_blocks = 0;

    while (replayed_tx < j_ring_blocks) {
        if (blk_read_block(j_ring_base + (slot % j_ring_blocks), j_desc_buf) != 0) {
            break;
        }
        const struct vfs_j_desc *jd = (const struct vfs_j_desc *)(const void *)j_desc_buf;
        if (jd->magic != VFS_J_HDR_MAGIC || jd->seq != seq ||
            jd->count == 0 || jd->count > VFS_J_MAX_BLOCKS || jd->count + 2 > j_ring_blocks) {
            break;
        }
        uint32_t count = jd->count;
        uint32_t expected_crc = jd->crc32;

        uint32_t c_slot = (slot + 1 + count) % j_ring_blocks;
        if (blk_read_block(j_ring_base + c_slot, j_commit_buf) != 0) {
            break;
        }
        const struct vfs_j_commit *jc = (const struct vfs_j_commit *)(const void *)j_commit_buf;
        uint32_t c_calc = crc32_update(0, j_commit_buf, 20);
        if (jc->magic != VFS_J_CMT_MAGIC || jc->count != count || jc->seq != seq ||
            jc->data_crc32 != expected_crc || jc->crc32 != c_calc) {
            break;
        }

        // Verify full CRC32 over descriptor (with crc32=0) + payload blocks.
        struct vfs_j_desc *jd_mut = (struct vfs_j_desc *)(void *)j_desc_buf;
        jd_mut->crc32 = 0;
        uint32_t crc = crc32_update(0, j_desc_buf, BLOCK_SIZE);
        bool io_ok = true;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t p_slot = (slot + 1 + i) % j_ring_blocks;
            if (blk_read_block(j_ring_base + p_slot, j_replay_buf) != 0) {
                io_ok = false;
                break;
            }
            crc = crc32_update(crc, j_replay_buf, BLOCK_SIZE);
        }
        if (!io_ok || crc != expected_crc) {
            break;
        }

        // Validate targets and replay payload blocks to home locations.
        bool targets_ok = true;
        for (uint32_t i = 0; i < count; i++) {
            if (jd->target_blocks[i] < sb.bitmap_start || jd->target_blocks[i] >= sb.total_blocks) {
                targets_ok = false;
                break;
            }
        }
        if (!targets_ok) {
            break;
        }
        for (uint32_t i = 0; i < count; i++) {
            uint32_t p_slot = (slot + 1 + i) % j_ring_blocks;
            if (blk_read_block(j_ring_base + p_slot, j_replay_buf) != 0 ||
                blk_write_block(jd->target_blocks[i], j_replay_buf) != 0) {
                return false;
            }
        }

        slot = (slot + count + 2) % j_ring_blocks;
        seq++;
        replayed_tx++;
        replayed_blocks += count;
    }

    if (replayed_tx > 0) {
        if (blk_flush() != 0 || write_journal_super(slot, seq) != 0 || blk_flush() != 0) {
            return false;
        }
        printf("[DISK] journal replay: %lu tx (%lu blocks)\n", replayed_tx, replayed_blocks);
    }

    j_tail = slot;
    j_ring_used = 0;
    j_seq = seq;
    stat_replayed_tx = replayed_tx;
    stat_replayed_blocks = replayed_blocks;
    return true;
}

static uint8_t *read_blocks(uint32_t start, uint32_t count)
{
    uint8_t *mem = (uint8_t *)(uintptr_t)alloc_pages(count);
    if (blk_read_contig(start, mem, count) != 0) {
        return NULL;
    }
    return mem;
}

struct vnode *vfs_disk_mount(void)
{
    uint8_t *blk0 = (uint8_t *)kmalloc(BLOCK_SIZE);
    if (!blk0) {
        return NULL;
    }
    int rerr = blk_read_block(0, blk0);
    bool ok = rerr == 0;
    memcpy(&sb, blk0, sizeof(sb));

    uint64_t disk_blocks = virtio_blk_capacity_sectors() / (BLOCK_SIZE / VIRTIO_BLK_SECTOR_SIZE);
    bool is_v5 = ok && sb.magic == VFS_DISK_MAGIC_V5 && sb.version == VFS_DISK_VERSION_V5;
    bool is_v4 = ok && sb.magic == VFS_DISK_MAGIC_V4 && sb.version == VFS_DISK_VERSION_V4;
    bool is_v3 = ok && sb.magic == VFS_DISK_MAGIC_V3 && sb.version == VFS_DISK_VERSION_V3;

    if (is_v5) {
        uint32_t saved_crc = sb.sb_crc32;
        memset(blk0 + 68, 0, sizeof(uint32_t));
        uint32_t calc_crc = crc32_update(0, blk0, BLOCK_SIZE);
        stat_csum_checks++;
        if (saved_crc != calc_crc) {
            stat_csum_errors++;
            printf("[DISK] vFS v5 superblock checksum mismatch (got=%x expect=%x)\n",
                   calc_crc, saved_crc);
            kfree(blk0);
            return NULL;
        }
    }
    kfree(blk0);

    if ((!is_v5 && !is_v4 && !is_v3) || sb.block_size != BLOCK_SIZE || sb.total_blocks > disk_blocks ||
        sb.inode_count <= VFS_DISK_ROOT_INO || sb.data_start >= sb.total_blocks ||
        (uint64_t)sb.bitmap_blocks * BLOCK_SIZE * 8 < sb.total_blocks ||
        (uint64_t)sb.inode_blocks * INODES_PER_BLOCK < sb.inode_count) {
        printf("[DISK] not a vFS v5/v4/v3 image (err=%d magic=%x version=%u); rebuild it with `make disk`\n",
               rerr, sb.magic, sb.version);
        return NULL;
    }

    csum_enabled = false;
    mounted_readonly = false;
    if (is_v5) {
        if (sb.incompat_features & ~VFS_INCOMPAT_SUPPORTED) {
            printf("[DISK] unsupported vFS v5 incompat features: %x\n",
                   sb.incompat_features & ~VFS_INCOMPAT_SUPPORTED);
            return NULL;
        }
        if (sb.ro_compat_features & ~VFS_RO_COMPAT_SUPPORTED) {
            printf("[DISK] unknown vFS v5 ro_compat features (%x); mounting read-only\n",
                   sb.ro_compat_features & ~VFS_RO_COMPAT_SUPPORTED);
            mounted_readonly = true;
        }
        bool has_journal = (sb.incompat_features & VFS_INCOMPAT_JOURNAL) != 0;
        if (has_journal) {
            if (sb.journal_start != 1 || sb.journal_blocks < 8 ||
                sb.journal_start + sb.journal_blocks > sb.bitmap_start) {
                printf("[DISK] invalid vFS v5 journal layout\n");
                return NULL;
            }
        }
        bool has_csum = (sb.ro_compat_features & VFS_RO_COMPAT_META_CSUM) != 0;
        has_extents = (sb.incompat_features & VFS_INCOMPAT_EXTENTS) != 0;
        has_reflink = (sb.incompat_features & VFS_INCOMPAT_REFLINK) != 0;
        if (has_csum) {
            if (sb.csum_start < sb.inode_start + sb.inode_blocks ||
                sb.csum_start + sb.csum_blocks > sb.data_start ||
                (uint64_t)sb.csum_blocks * PTRS_PER_BLOCK < sb.total_blocks) {
                printf("[DISK] invalid vFS v5 checksum table layout\n");
                return NULL;
            }
        }
        if (has_reflink) {
            uint32_t min_start = has_csum ? sb.csum_start + sb.csum_blocks : sb.inode_start + sb.inode_blocks;
            if (sb.refcnt_start < min_start ||
                sb.refcnt_start + sb.refcnt_blocks > sb.data_start ||
                (uint64_t)sb.refcnt_blocks * REFCNTS_PER_BLOCK < sb.total_blocks) {
                printf("[DISK] invalid vFS v5 refcnt table layout\n");
                return NULL;
            }
        }
        if (has_journal && !journal_replay_on_mount()) {
            return NULL;
        }
        mounted_version = 5;
        journal_enabled = has_journal;
    } else if (is_v4) {
        sb.compat_features = 0;
        sb.ro_compat_features = 0;
        sb.incompat_features = VFS_INCOMPAT_JOURNAL;
        sb.csum_start = 0;
        sb.csum_blocks = 0;
        sb.sb_crc32 = 0;
        if (sb.journal_start != 1 || sb.journal_blocks < 8 ||
            sb.journal_start + sb.journal_blocks > sb.bitmap_start) {
            printf("[DISK] invalid vFS v4 journal layout\n");
            return NULL;
        }
        if (!journal_replay_on_mount()) {
            return NULL;
        }
        mounted_version = 4;
        journal_enabled = true;
    } else {
        sb.journal_start = 0;
        sb.journal_blocks = 0;
        sb.compat_features = 0;
        sb.ro_compat_features = 0;
        sb.incompat_features = 0;
        sb.csum_start = 0;
        sb.csum_blocks = 0;
        sb.sb_crc32 = 0;
        mounted_version = 3;
        journal_enabled = false;
    }

    bitmap = read_blocks(sb.bitmap_start, sb.bitmap_blocks);
    inode_table = (struct vfs_disk_inode *)(void *)read_blocks(sb.inode_start, sb.inode_blocks);
    if (!bitmap || !inode_table) {
        return NULL;
    }

    if (is_v5 && (sb.ro_compat_features & VFS_RO_COMPAT_META_CSUM)) {
        csum_table = (uint32_t *)(void *)read_blocks(sb.csum_start, sb.csum_blocks);
        checkpoint_csum_dirty = (bool *)kzalloc(sb.csum_blocks * sizeof(bool));
        if (!csum_table || !checkpoint_csum_dirty) {
            return NULL;
        }
        for (uint32_t i = 0; i < sb.bitmap_blocks; i++) {
            uint32_t blk = sb.bitmap_start + i;
            uint32_t got = crc32_update(0, bitmap + (size_t)i * BLOCK_SIZE, BLOCK_SIZE);
            stat_csum_checks++;
            if (got != csum_table[blk]) {
                stat_csum_errors++;
                printf("[DISK] bitmap checksum mismatch on block %u (got=%x expect=%x)\n",
                       blk, got, csum_table[blk]);
                return NULL;
            }
        }
        for (uint32_t i = 0; i < sb.inode_blocks; i++) {
            uint32_t blk = sb.inode_start + i;
            uint32_t got = crc32_update(0, (const uint8_t *)inode_table + (size_t)i * BLOCK_SIZE, BLOCK_SIZE);
            stat_csum_checks++;
            if (got != csum_table[blk]) {
                stat_csum_errors++;
                printf("[DISK] inode table checksum mismatch on block %u (got=%x expect=%x)\n",
                       blk, got, csum_table[blk]);
                return NULL;
            }
        }
        csum_enabled = true;
    }

    if (has_reflink) {
        refcnt_table = (uint16_t *)(void *)read_blocks(sb.refcnt_start, sb.refcnt_blocks);
        refcnt_dirty = (bool *)kzalloc(sb.refcnt_blocks * sizeof(bool));
        checkpoint_refcnt_dirty = (bool *)kzalloc(sb.refcnt_blocks * sizeof(bool));
        if (!refcnt_table || !refcnt_dirty || !checkpoint_refcnt_dirty) {
            return NULL;
        }
        if (csum_enabled) {
            for (uint32_t i = 0; i < sb.refcnt_blocks; i++) {
                uint32_t blk = sb.refcnt_start + i;
                uint32_t got = crc32_update(0, (const uint8_t *)refcnt_table + (size_t)i * BLOCK_SIZE, BLOCK_SIZE);
                stat_csum_checks++;
                if (got != csum_table[blk]) {
                    stat_csum_errors++;
                    printf("[DISK] refcnt table checksum mismatch on block %u (got=%x expect=%x)\n",
                           blk, got, csum_table[blk]);
                    return NULL;
                }
            }
        }
    }

    if (journal_enabled) {
        checkpoint_bitmap = (uint8_t *)(uintptr_t)alloc_pages(sb.bitmap_blocks);
        memcpy(checkpoint_bitmap, bitmap, (size_t)sb.bitmap_blocks * BLOCK_SIZE);
        bitmap_dirty = (bool *)kzalloc(sb.bitmap_blocks * sizeof(bool));
        checkpoint_bitmap_dirty = (bool *)kzalloc(sb.bitmap_blocks * sizeof(bool));
        inode_dirty = (bool *)kzalloc(sb.inode_blocks * sizeof(bool));
        checkpoint_inode_dirty = (bool *)kzalloc(sb.inode_blocks * sizeof(bool));
        if (!bitmap_dirty || !checkpoint_bitmap_dirty || !inode_dirty || !checkpoint_inode_dirty) {
            return NULL;
        }
    }

    size_t table_bytes = align_up(sb.inode_count * sizeof(struct vnode *), PAGE_SIZE);
    vnode_table = (struct vnode **)(uintptr_t)alloc_pages(table_bytes / PAGE_SIZE);

    for (uint32_t b = sb.data_start; b < sb.total_blocks; b++) {
        free_blocks += !(bitmap[b / 8] & (1U << (b % 8)));
    }

    // Reclaim files that were deleted while still open when the system last stopped.
    bool reclaimed = false;
    vfs_disk_tx_begin();
    for (uint32_t ino = VFS_DISK_ROOT_INO + 1; ino < sb.inode_count; ino++) {
        if (inode_table[ino].mode != 0 && inode_table[ino].nlink == 0) {
            free_blocks_from(&inode_table[ino], 0);
            memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
            flush_inode(ino);
            reclaimed = true;
        }
    }
    vfs_disk_tx_end();
    if (reclaimed && journal_enabled) {
        vfs_disk_sync_all();
    }
    return get_vnode(VFS_DISK_ROOT_INO);
}

// ===== /proc/vos/fs =====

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

size_t vfs_disk_proc_status(char *buf, size_t max)
{
    if (!buf || max == 0) {
        return 0;
    }
    disk_lock_acquire();
    size_t pos = 0;
    pos = append_kv(buf, max, pos, "version", mounted_version);
    pos = append_kv(buf, max, pos, "journal_blocks", sb.journal_blocks);
    pos = append_kv(buf, max, pos, "compat_features", sb.compat_features);
    pos = append_kv(buf, max, pos, "ro_compat_features", sb.ro_compat_features);
    pos = append_kv(buf, max, pos, "incompat_features", sb.incompat_features);
    pos = append_kv(buf, max, pos, "csum_blocks", sb.csum_blocks);
    pos = append_kv(buf, max, pos, "csum_checks", stat_csum_checks);
    pos = append_kv(buf, max, pos, "csum_errors", stat_csum_errors);
    pos = append_kv(buf, max, pos, "extents", has_extents ? 1 : 0);
    pos = append_kv(buf, max, pos, "reflink", has_reflink ? 1 : 0);
    pos = append_kv(buf, max, pos, "reflink_clones", stat_reflink_clones);
    pos = append_kv(buf, max, pos, "journal_bios", stat_journal_bios);
    pos = append_kv(buf, max, pos, "tx_commits", stat_tx_commits);
    pos = append_kv(buf, max, pos, "tx_blocks", stat_tx_blocks);
    pos = append_kv(buf, max, pos, "checkpoints", stat_checkpoints);
    pos = append_kv(buf, max, pos, "replayed_tx", stat_replayed_tx);
    pos = append_kv(buf, max, pos, "replayed_blocks", stat_replayed_blocks);
    pos = append_kv(buf, max, pos, "cache_hits", stat_cache_hits);
    pos = append_kv(buf, max, pos, "cache_misses", stat_cache_misses);
    pos = append_kv(buf, max, pos, "dirty_data", count_dirty_data());
    pos = append_kv(buf, max, pos, "dirty_meta", count_dirty_meta());
    pos = append_kv(buf, max, pos, "data_flushes", stat_data_flushes);
    disk_lock_release();

    uint64_t dc_hits = 0, dc_misses = 0, dc_entries = 0, dc_inv = 0;
    vfs_dcache_stats(&dc_hits, &dc_misses, &dc_entries, &dc_inv);
    pos = append_kv(buf, max, pos, "dcache_hits", dc_hits);
    pos = append_kv(buf, max, pos, "dcache_misses", dc_misses);
    pos = append_kv(buf, max, pos, "dcache_entries", dc_entries);
    pos = append_kv(buf, max, pos, "dcache_invalidations", dc_inv);
    return pos;
}
