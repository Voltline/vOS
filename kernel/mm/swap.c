// FILE: kernel/mm/swap.c
// Anonymous-page compression pool (zpool) and disk swap area (Phase 27 N4a).
//
// Lock ordering: mm->lock -> zpool_lock / swap_disk_lock -> swap_vn->lock -> disk_lock -> pmm_lock.
// Neither zpool nor disk swap allocates via kmalloc(): backing pages and slot directories use
// single-page PMM allocations (alloc_pages_try(1) / free_page()) so freed memory always returns
// to PMM and never panics under memory pressure.

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "swap.h"
#include "syscall.h"
#include "vfs.h"

// ===== Fast lossless 4 KiB page compressor (LZ4-style block format) =====
// Format:
//   byte 0 == 0x00: all-zero 4 KiB page (total length 1)
//   byte 0 == 0x01: LZ4-style token stream expanding to exactly PAGE_SIZE bytes:
//     token = (lit_hi << 4) | match_hi
//     if lit_hi == 15: add extended bytes (255 continues)
//     literal bytes[lit_len]
//     if more bytes remain: 16-bit LE offset, then match_len = match_hi + 4 (+ ext if 15)

#define ZPOOL_MAX_COMP_BYTES 2016U
#define ZCOMP_HASH_BITS      9U
#define ZCOMP_HASH_SIZE      (1U << ZCOMP_HASH_BITS)
#define ZCOMP_MIN_MATCH      4U
#define ZCOMP_NO_POS         0xffffU

static uint16_t zcomp_htab[ZCOMP_HASH_SIZE];
static uint8_t zcomp_scratch[PAGE_SIZE];

static inline uint32_t zcomp_read32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline unsigned zcomp_hash4(uint32_t v)
{
    return (v * 2654435761U) >> (32U - ZCOMP_HASH_BITS);
}

static bool page_is_zero(const uint8_t *src)
{
    const uint64_t *w = (const uint64_t *)(const void *)src;
    for (size_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); i++) {
        if (w[i] != 0) {
            return false;
        }
    }
    return true;
}

static size_t zcomp_emit_ext(uint8_t *dst, size_t op, size_t cap, size_t val)
{
    while (val >= 255) {
        if (op >= cap) {
            return cap + 1;
        }
        dst[op++] = 255;
        val -= 255;
    }
    if (op >= cap) {
        return cap + 1;
    }
    dst[op++] = (uint8_t)val;
    return op;
}

// Caller holds zpool_lock (guards zcomp_htab and zcomp_scratch).
// Returns compressed length (1..dst_cap), or 0 if incompressible (> dst_cap).
static size_t zcomp_compress(const uint8_t *src, uint8_t *dst, size_t dst_cap)
{
    if (dst_cap == 0) {
        return 0;
    }
    if (page_is_zero(src)) {
        dst[0] = 0x00;
        return 1;
    }

    for (size_t i = 0; i < ZCOMP_HASH_SIZE; i++) {
        zcomp_htab[i] = ZCOMP_NO_POS;
    }

    size_t op = 0;
    dst[op++] = 0x01;

    size_t ip = 0;
    size_t anchor = 0;
    const size_t limit = PAGE_SIZE - 8;

    while (ip < limit) {
        uint32_t seq = zcomp_read32(src + ip);
        unsigned h = zcomp_hash4(seq);
        uint16_t ref = zcomp_htab[h];
        zcomp_htab[h] = (uint16_t)ip;

        if (ref == ZCOMP_NO_POS || ip - ref > 0xffffU || zcomp_read32(src + ref) != seq) {
            ip++;
            continue;
        }

        size_t match_off = ip - ref;
        size_t match_len = ZCOMP_MIN_MATCH;
        while (ip + match_len < PAGE_SIZE && src[ref + match_len] == src[ip + match_len]) {
            match_len++;
        }

        size_t lit_len = ip - anchor;
        if (op >= dst_cap) {
            return 0;
        }
        size_t tok_pos = op++;
        size_t lit_hi = lit_len < 15 ? lit_len : 15;
        size_t m_code = match_len - ZCOMP_MIN_MATCH;
        size_t match_hi = m_code < 15 ? m_code : 15;
        dst[tok_pos] = (uint8_t)((lit_hi << 4) | match_hi);

        if (lit_hi == 15) {
            op = zcomp_emit_ext(dst, op, dst_cap, lit_len - 15);
            if (op > dst_cap) {
                return 0;
            }
        }
        if (op + lit_len + 2 > dst_cap) {
            return 0;
        }
        if (lit_len > 0) {
            memcpy(dst + op, src + anchor, lit_len);
            op += lit_len;
        }
        dst[op++] = (uint8_t)(match_off & 0xffU);
        dst[op++] = (uint8_t)((match_off >> 8) & 0xffU);

        if (match_hi == 15) {
            op = zcomp_emit_ext(dst, op, dst_cap, m_code - 15);
            if (op > dst_cap) {
                return 0;
            }
        }

        ip += match_len;
        anchor = ip;
    }

    size_t tail_len = PAGE_SIZE - anchor;
    if (tail_len > 0) {
        if (op >= dst_cap) {
            return 0;
        }
        size_t lit_hi = tail_len < 15 ? tail_len : 15;
        dst[op++] = (uint8_t)(lit_hi << 4);
        if (lit_hi == 15) {
            op = zcomp_emit_ext(dst, op, dst_cap, tail_len - 15);
            if (op > dst_cap) {
                return 0;
            }
        }
        if (op + tail_len > dst_cap) {
            return 0;
        }
        memcpy(dst + op, src + anchor, tail_len);
        op += tail_len;
    }

    return op <= dst_cap ? op : 0;
}

static bool zcomp_decompress(const uint8_t *src, size_t src_len, uint8_t *dst)
{
    if (src_len == 0) {
        return false;
    }
    if (src[0] == 0x00) {
        if (src_len != 1) {
            return false;
        }
        memset(dst, 0, PAGE_SIZE);
        return true;
    }
    if (src[0] != 0x01) {
        return false;
    }

    size_t ip = 1;
    size_t op = 0;

    while (ip < src_len) {
        uint8_t tok = src[ip++];
        size_t lit_len = (size_t)(tok >> 4);
        if (lit_len == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) {
                    return false;
                }
                b = src[ip++];
                lit_len += b;
            } while (b == 255);
        }
        if (ip + lit_len > src_len || op + lit_len > PAGE_SIZE) {
            return false;
        }
        if (lit_len > 0) {
            memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip == src_len) {
            break;
        }
        if (ip + 2 > src_len) {
            return false;
        }
        size_t match_off = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
        ip += 2;
        if (match_off == 0 || match_off > op) {
            return false;
        }
        size_t match_len = (size_t)(tok & 0x0fU) + ZCOMP_MIN_MATCH;
        if ((tok & 0x0fU) == 15) {
            uint8_t b;
            do {
                if (ip >= src_len) {
                    return false;
                }
                b = src[ip++];
                match_len += b;
            } while (b == 255);
        }
        if (op + match_len > PAGE_SIZE) {
            return false;
        }
        size_t ref = op - match_off;
        for (size_t i = 0; i < match_len; i++) {
            dst[op + i] = dst[ref + i];
        }
        op += match_len;
    }

    return op == PAGE_SIZE;
}

// ===== 4 KiB PMM-backed slab zpool =====

#define ZPOOL_CLASSES        7U
#define ZPOOL_HEADER_SIZE    64U
#define ZPOOL_SLOT_DIRS      1024U // Directories come one page at a time, as they fill
#define ZPOOL_SLOTS_PER_DIR  (PAGE_SIZE / 16U) // 256 slots per 4 KiB page
#define ZPOOL_MAX_SLOTS      (ZPOOL_SLOT_DIRS * ZPOOL_SLOTS_PER_DIR) // 262144 pages, 1 GiB before compression

static const uint16_t zclass_size[ZPOOL_CLASSES] = {64, 128, 256, 512, 1008, 1344, 2016};
static const uint8_t zclass_cap[ZPOOL_CLASSES] = {63, 31, 15, 7, 4, 3, 2};

struct zpage {
    uint64_t free_mask;
    uint8_t cls;
    uint8_t used;
    uint8_t cap;
    uint8_t pad[5];
    struct zpage *prev;
    struct zpage *next;
    uint8_t reserved[32];
};
_Static_assert(sizeof(struct zpage) == ZPOOL_HEADER_SIZE, "zpage header must be 64 bytes");

struct zslot {
    struct zpage *zp;
    union {
        uint16_t comp_len;
        uint16_t next_free; // only while this slot has no references
    };
    uint16_t refs;
    uint8_t chunk;
    uint8_t pad[3];
};
_Static_assert(sizeof(struct zslot) == 16, "zslot must be 16 bytes");

static struct mutex zpool_lock = MUTEX_INIT("zpool");
static struct zpage *zclass_partial[ZPOOL_CLASSES];
// A zero page needs neither a slot nor a backing chunk. This value is
// outside the slot range and round-trips through the 32-bit swap PTE field.
#define ZPOOL_ZERO_SLOT 0xffffffffU
#define ZDIR_WORDS (ZPOOL_SLOT_DIRS / 64U)
_Static_assert(ZPOOL_SLOT_DIRS % 64U == 0, "whole directory bitmap words");
struct zdir {
    struct zslot *slots;
    uint16_t used;
    uint16_t first_free;
    uint16_t next_new;
};
static struct zdir zslot_dir[ZPOOL_SLOT_DIRS];
static uint64_t zdir_present[ZDIR_WORDS], zdir_partial[ZDIR_WORDS];
static uint64_t zpool_dir_pages, zpool_zero_stores, zpool_zero_loads;

static uint64_t zpool_stored_pages;
static uint64_t zpool_backing_pages;
static uint64_t zpool_compresses;
static uint64_t zpool_decompresses;
static uint64_t zpool_rejected;

static inline struct zslot *zpool_slot_ptr(uint32_t slot)
{
    if (slot >= ZPOOL_MAX_SLOTS) {
        return NULL;
    }
    struct zslot *page = zslot_dir[slot / ZPOOL_SLOTS_PER_DIR].slots;
    return page ? &page[slot % ZPOOL_SLOTS_PER_DIR] : NULL;
}

static unsigned zpool_pick_class(size_t len)
{
    for (unsigned c = 0; c < ZPOOL_CLASSES; c++) {
        if (len <= zclass_size[c]) {
            return c;
        }
    }
    return ZPOOL_CLASSES;
}

static void zpage_list_add(unsigned cls, struct zpage *zp)
{
    zp->prev = NULL;
    zp->next = zclass_partial[cls];
    if (zclass_partial[cls]) {
        zclass_partial[cls]->prev = zp;
    }
    zclass_partial[cls] = zp;
}

static void zpage_list_remove(unsigned cls, struct zpage *zp)
{
    if (zp->prev) {
        zp->prev->next = zp->next;
    } else {
        zclass_partial[cls] = zp->next;
    }
    if (zp->next) {
        zp->next->prev = zp->prev;
    }
    zp->prev = NULL;
    zp->next = NULL;
}

static inline uint8_t *zpage_chunk_ptr(struct zpage *zp, uint8_t chunk)
{
    return (uint8_t *)zp + ZPOOL_HEADER_SIZE + (size_t)chunk * zclass_size[zp->cls];
}

// Fill existing directories first. Free slots form an intrusive list, so
// even a nearly full pool needs at most two small bitmap searches.
static int zpool_alloc_slot_locked(uint32_t *out_slot)
{
    unsigned word = 0;
    while (word < ZDIR_WORDS && !zdir_partial[word]) word++;
    unsigned dir;
    if (word < ZDIR_WORDS) {
        dir = word * 64U + __builtin_ctzll(zdir_partial[word]);
    } else {
        word = 0;
        while (word < ZDIR_WORDS && !~zdir_present[word]) word++;
        if (word == ZDIR_WORDS) return -ENOMEM;
        paddr_t pa = alloc_pages_try(1);
        if (!pa) return -ENOMEM;
        dir = word * 64U + __builtin_ctzll(~zdir_present[word]);
        memset((void *)(uintptr_t)pa, 0, PAGE_SIZE);
        zslot_dir[dir] = (struct zdir){.slots = (struct zslot *)(uintptr_t)pa,
                                      .first_free = ZPOOL_SLOTS_PER_DIR};
        zdir_present[word] |= 1ULL << (dir % 64U);
        zdir_partial[word] |= 1ULL << (dir % 64U);
        zpool_dir_pages++;
    }
    struct zdir *d = &zslot_dir[dir];
    unsigned index = d->first_free;
    if (index == ZPOOL_SLOTS_PER_DIR) {
        index = d->next_new++;
    } else {
        d->first_free = d->slots[index].next_free;
    }
    if (++d->used == ZPOOL_SLOTS_PER_DIR) {
        zdir_partial[word] &= ~(1ULL << (dir % 64U));
    }
    *out_slot = dir * ZPOOL_SLOTS_PER_DIR + index;
    return 0;
}

static void zpool_free_slot_locked(uint32_t slot)
{
    unsigned dir = slot / ZPOOL_SLOTS_PER_DIR;
    unsigned index = slot % ZPOOL_SLOTS_PER_DIR;
    unsigned word = dir / 64U;
    uint64_t bit = 1ULL << (dir % 64U);
    struct zdir *d = &zslot_dir[dir];
    if (--d->used == 0) {
        zdir_present[word] &= ~bit;
        zdir_partial[word] &= ~bit;
        free_page((paddr_t)(uintptr_t)d->slots);
        d->slots = NULL;
        zpool_dir_pages--;
    } else {
        d->slots[index] = (struct zslot){.next_free = d->first_free};
        d->first_free = (uint16_t)index;
        zdir_partial[word] |= bit;
    }
}

static struct zpage *zpool_alloc_chunk_locked(unsigned cls, uint8_t *out_chunk)
{
    struct zpage *zp = zclass_partial[cls];
    if (!zp) {
        uint64_t cap_pages = pmm_total_pages() / 4;
        if (cap_pages < 64) {
            cap_pages = 64;
        }
        if (zpool_backing_pages >= cap_pages) {
            return NULL;
        }
        paddr_t pa = alloc_pages_try(1);
        if (pa == 0) {
            return NULL;
        }
        zp = (struct zpage *)(uintptr_t)pa;
        memset(zp, 0, ZPOOL_HEADER_SIZE);
        zp->cls = (uint8_t)cls;
        zp->cap = zclass_cap[cls];
        zp->used = 0;
        zp->free_mask = (zp->cap == 64) ? ~0ULL : ((1ULL << zp->cap) - 1ULL);
        zpool_backing_pages++;
        zpage_list_add(cls, zp);
    }

    int bit = __builtin_ctzll(zp->free_mask);
    zp->free_mask &= ~(1ULL << bit);
    zp->used++;
    if (zp->used == zp->cap) {
        zpage_list_remove(cls, zp);
    }
    *out_chunk = (uint8_t)bit;
    return zp;
}

static void zpool_free_chunk_locked(struct zpage *zp, uint8_t chunk)
{
    unsigned cls = zp->cls;
    bool was_full = (zp->used == zp->cap);
    zp->free_mask |= (1ULL << chunk);
    zp->used--;
    if (zp->used == 0) {
        if (!was_full) {
            zpage_list_remove(cls, zp);
        }
        zpool_backing_pages--;
        free_page((paddr_t)(uintptr_t)zp);
    } else if (was_full) {
        zpage_list_add(cls, zp);
    }
}

int swap_zpool_store(paddr_t pa, uint32_t *out_slot)
{
    if (!out_slot) {
        return -EINVAL;
    }
    mutex_lock(&zpool_lock);
    size_t comp_len = zcomp_compress((const uint8_t *)(uintptr_t)pa, zcomp_scratch, ZPOOL_MAX_COMP_BYTES);
    if (comp_len == 0) {
        zpool_rejected++;
        mutex_unlock(&zpool_lock);
        return -E2BIG;
    }
    if (comp_len == 1 && zcomp_scratch[0] == 0) {
        *out_slot = ZPOOL_ZERO_SLOT;
        zpool_zero_stores++;
        zpool_compresses++;
        mutex_unlock(&zpool_lock);
        return 0;
    }
    unsigned cls = zpool_pick_class(comp_len);
    if (cls >= ZPOOL_CLASSES) {
        zpool_rejected++;
        mutex_unlock(&zpool_lock);
        return -E2BIG;
    }
    uint32_t slot = 0;
    int err = zpool_alloc_slot_locked(&slot);
    if (err != 0) {
        mutex_unlock(&zpool_lock);
        return err;
    }
    uint8_t chunk = 0;
    struct zpage *zp = zpool_alloc_chunk_locked(cls, &chunk);
    if (!zp) {
        zpool_free_slot_locked(slot);
        mutex_unlock(&zpool_lock);
        return -ENOMEM;
    }
    memcpy(zpage_chunk_ptr(zp, chunk), zcomp_scratch, comp_len);
    struct zslot *zs = zpool_slot_ptr(slot);
    zs->zp = zp;
    zs->comp_len = (uint16_t)comp_len;
    zs->refs = 1;
    zs->chunk = chunk;
    zpool_stored_pages++;
    zpool_compresses++;
    *out_slot = slot;
    mutex_unlock(&zpool_lock);
    return 0;
}

int swap_zpool_load(uint32_t slot, paddr_t dst_pa)
{
    mutex_lock(&zpool_lock);
    if (slot == ZPOOL_ZERO_SLOT) {
        zpool_zero_loads++;
        zpool_decompresses++;
        mutex_unlock(&zpool_lock);
        memset((void *)(uintptr_t)dst_pa, 0, PAGE_SIZE);
        return 0;
    }
    struct zslot *zs = zpool_slot_ptr(slot);
    if (!zs || !zs->zp || zs->refs == 0) {
        mutex_unlock(&zpool_lock);
        return -ENOENT;
    }
    bool ok = zcomp_decompress(zpage_chunk_ptr(zs->zp, zs->chunk), zs->comp_len,
                               (uint8_t *)(uintptr_t)dst_pa);
    if (ok) {
        zpool_decompresses++;
    }
    mutex_unlock(&zpool_lock);
    return ok ? 0 : -EIO;
}

// ===== Disk swap area (SYS_swapon = 224, SYS_swapoff = 225) =====

#define SWAP_MAX_SLOTS      32768U
#define SWAP_REFS_PER_PAGE  (PAGE_SIZE / sizeof(uint16_t)) // 2048
#define SWAP_REF_DIRS       (SWAP_MAX_SLOTS / SWAP_REFS_PER_PAGE) // 16

static struct mutex swap_disk_lock = MUTEX_INIT("swap_disk");
static struct vnode *swap_vn;
static bool swap_draining;
static uint32_t swap_total_slots;
static uint32_t swap_used_slots;
static uint32_t swap_cursor;
static uint16_t *swap_refs_dir[SWAP_REF_DIRS];
static uint64_t swap_outs;
static uint64_t swap_ins;

static inline uint16_t *swap_ref_ptr(uint32_t slot)
{
    if (slot >= swap_total_slots) {
        return NULL;
    }
    uint16_t *page = swap_refs_dir[slot / SWAP_REFS_PER_PAGE];
    return page ? &page[slot % SWAP_REFS_PER_PAGE] : NULL;
}

static void swap_free_refs_locked(void)
{
    for (uint32_t i = 0; i < SWAP_REF_DIRS; i++) {
        if (swap_refs_dir[i]) {
            free_page((paddr_t)(uintptr_t)swap_refs_dir[i]);
            swap_refs_dir[i] = NULL;
        }
    }
}

bool swap_disk_active(void)
{
    return __atomic_load_n(&swap_vn, __ATOMIC_ACQUIRE) != NULL &&
           !__atomic_load_n(&swap_draining, __ATOMIC_ACQUIRE);
}

// Pages the swap area can hold, for the commitment limit
size_t swap_disk_total_pages(void)
{
    return __atomic_load_n(&swap_vn, __ATOMIC_ACQUIRE) ? __atomic_load_n(&swap_total_slots, __ATOMIC_RELAXED) : 0;
}

int swap_disk_store(paddr_t pa, uint32_t *out_slot)
{
    if (!out_slot) {
        return -EINVAL;
    }
    mutex_lock(&swap_disk_lock);
    if (!swap_vn || swap_draining) {
        mutex_unlock(&swap_disk_lock);
        return -ENOSPC;
    }
    uint32_t slot = SWAP_MAX_SLOTS;
    for (uint32_t i = 0; i < swap_total_slots; i++) {
        uint32_t s = (swap_cursor + i) % swap_total_slots;
        uint16_t *rp = swap_ref_ptr(s);
        if (rp && *rp == 0) {
            slot = s;
            swap_cursor = (s + 1) % swap_total_slots;
            break;
        }
    }
    if (slot >= swap_total_slots) {
        mutex_unlock(&swap_disk_lock);
        return -ENOSPC;
    }
    uint16_t *rp = swap_ref_ptr(slot);
    *rp = 1;
    swap_used_slots++;

    size_t off = (size_t)(slot + 1U) * PAGE_SIZE; // Page 0 reserved
    vfs_mutex_lock(&swap_vn->lock);
    ssize_t n = swap_vn->ops->write(swap_vn, off, (const void *)(uintptr_t)pa, PAGE_SIZE, 0);
    vfs_mutex_unlock(&swap_vn->lock);
    if (n != (ssize_t)PAGE_SIZE) {
        *rp = 0;
        swap_used_slots--;
        mutex_unlock(&swap_disk_lock);
        return n < 0 ? (int)n : -EIO;
    }
    swap_outs++;
    *out_slot = slot;
    mutex_unlock(&swap_disk_lock);
    return 0;
}

int swap_disk_load(uint32_t slot, paddr_t dst_pa)
{
    mutex_lock(&swap_disk_lock);
    if (!swap_vn) {
        mutex_unlock(&swap_disk_lock);
        return -ENOENT;
    }
    uint16_t *rp = swap_ref_ptr(slot);
    if (!rp || *rp == 0) {
        mutex_unlock(&swap_disk_lock);
        return -ENOENT;
    }
    size_t off = (size_t)(slot + 1U) * PAGE_SIZE;
    vfs_mutex_lock(&swap_vn->lock);
    ssize_t n = swap_vn->ops->read(swap_vn, off, (void *)(uintptr_t)dst_pa, PAGE_SIZE, 0);
    vfs_mutex_unlock(&swap_vn->lock);
    if (n != (ssize_t)PAGE_SIZE) {
        mutex_unlock(&swap_disk_lock);
        return n < 0 ? (int)n : -EIO;
    }
    swap_ins++;
    mutex_unlock(&swap_disk_lock);
    return 0;
}

// ===== Shared refcount operations =====

void swap_get(unsigned type, uint32_t slot)
{
    if (type == PTE_SWAP_TYPE_ZPOOL) {
        if (slot == ZPOOL_ZERO_SLOT) return;
        mutex_lock(&zpool_lock);
        struct zslot *zs = zpool_slot_ptr(slot);
        if (zs && zs->refs > 0 && zs->refs < 0xffffU) {
            zs->refs++;
        }
        mutex_unlock(&zpool_lock);
    } else if (type == PTE_SWAP_TYPE_DISK) {
        mutex_lock(&swap_disk_lock);
        uint16_t *rp = swap_ref_ptr(slot);
        if (rp && *rp > 0 && *rp < 0xffffU) {
            (*rp)++;
        }
        mutex_unlock(&swap_disk_lock);
    }
}

void swap_put(unsigned type, uint32_t slot)
{
    if (type == PTE_SWAP_TYPE_ZPOOL) {
        if (slot == ZPOOL_ZERO_SLOT) return;
        mutex_lock(&zpool_lock);
        struct zslot *zs = zpool_slot_ptr(slot);
        if (zs && zs->refs > 0) {
            zs->refs--;
            if (zs->refs == 0 && zs->zp) {
                struct zpage *zp = zs->zp;
                uint8_t chunk = zs->chunk;
                zpool_free_slot_locked(slot);
                zpool_stored_pages--;
                zpool_free_chunk_locked(zp, chunk);
            }
        }
        mutex_unlock(&zpool_lock);
    } else if (type == PTE_SWAP_TYPE_DISK) {
        mutex_lock(&swap_disk_lock);
        uint16_t *rp = swap_ref_ptr(slot);
        if (rp && *rp > 0) {
            (*rp)--;
            if (*rp == 0) {
                swap_used_slots--;
            }
        }
        mutex_unlock(&swap_disk_lock);
    }
}

void swap_get_stats(struct swap_stats *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    mutex_lock(&zpool_lock);
    out->zpool_stored_pages = zpool_stored_pages;
    out->zpool_backing_pages = zpool_backing_pages;
    out->zpool_compresses = zpool_compresses;
    out->zpool_decompresses = zpool_decompresses;
    out->zpool_rejected = zpool_rejected;
    out->zpool_dir_pages = zpool_dir_pages;
    out->zpool_zero_stores = zpool_zero_stores;
    out->zpool_zero_loads = zpool_zero_loads;
    mutex_unlock(&zpool_lock);

    mutex_lock(&swap_disk_lock);
    out->disk_total_pages = swap_vn ? swap_total_slots : 0;
    out->disk_used_pages = swap_vn ? swap_used_slots : 0;
    out->disk_swapouts = swap_outs;
    out->disk_swapins = swap_ins;
    mutex_unlock(&swap_disk_lock);
}

// ===== Syscalls =====

static int swap_copy_path(vaddr_t path_va, char *path)
{
    ssize_t n = copy_strn_from_user(proc_current()->root_pt, path, path_va, VFS_PATH_MAX);
    if (n < 0) {
        return -EFAULT;
    }
    if (n >= VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    if (n == 0) {
        return -ENOENT;
    }
    return 0;
}

long sys_swapon(vaddr_t path_va, int flags)
{
    (void)flags;
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    if (!path) {
        return -ENOMEM;
    }
    int err = swap_copy_path(path_va, path);
    struct vnode *vn = NULL;
    if (err == 0) {
        err = vfs_lookupat(NULL, path, true, &vn);
    }
    kfree(path);
    if (err != 0) {
        return err;
    }
    if (vn->type != VNODE_FILE || vn->dev != DEV_DISK || !vn->ops->read || !vn->ops->write) {
        vnode_put(vn);
        return -EINVAL;
    }
    if (vn->size < 16 * PAGE_SIZE) {
        vnode_put(vn);
        return -EINVAL;
    }
    uint32_t total = (uint32_t)((vn->size / PAGE_SIZE) - 1);
    if (total > SWAP_MAX_SLOTS) {
        total = SWAP_MAX_SLOTS;
    }
    uint32_t needed_pages = (total + SWAP_REFS_PER_PAGE - 1) / SWAP_REFS_PER_PAGE;

    mutex_lock(&swap_disk_lock);
    if (swap_vn) {
        mutex_unlock(&swap_disk_lock);
        vnode_put(vn);
        return -EBUSY;
    }
    for (uint32_t i = 0; i < needed_pages; i++) {
        paddr_t pa = alloc_pages_try(1);
        if (pa == 0) {
            swap_free_refs_locked();
            mutex_unlock(&swap_disk_lock);
            vnode_put(vn);
            return -ENOMEM;
        }
        memset((void *)(uintptr_t)pa, 0, PAGE_SIZE);
        swap_refs_dir[i] = (uint16_t *)(uintptr_t)pa;
    }
    swap_total_slots = total;
    swap_used_slots = 0;
    swap_cursor = 0;
    __atomic_store_n(&swap_draining, false, __ATOMIC_RELEASE);
    __atomic_store_n(&swap_vn, vn, __ATOMIC_RELEASE); // Takes vn ref from lookup
    mutex_unlock(&swap_disk_lock);
    return 0;
}

long sys_swapoff(vaddr_t path_va)
{
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    if (!path) {
        return -ENOMEM;
    }
    int err = swap_copy_path(path_va, path);
    struct vnode *vn = NULL;
    if (err == 0) {
        err = vfs_lookupat(NULL, path, true, &vn);
    }
    kfree(path);
    if (err != 0) {
        return err;
    }

    mutex_lock(&swap_disk_lock);
    if (!swap_vn || swap_vn != vn) {
        mutex_unlock(&swap_disk_lock);
        vnode_put(vn);
        return -EINVAL;
    }
    __atomic_store_n(&swap_draining, true, __ATOMIC_RELEASE);
    mutex_unlock(&swap_disk_lock);
    vnode_put(vn);

    // Fault back every disk-swapped PTE across all address spaces (outside swap_disk_lock).
    err = mm_swapoff_disk();
    if (err != 0) {
        mutex_lock(&swap_disk_lock);
        __atomic_store_n(&swap_draining, false, __ATOMIC_RELEASE);
        mutex_unlock(&swap_disk_lock);
        return err;
    }

    mutex_lock(&swap_disk_lock);
    if (swap_used_slots != 0) {
        __atomic_store_n(&swap_draining, false, __ATOMIC_RELEASE);
        mutex_unlock(&swap_disk_lock);
        return -EBUSY;
    }
    struct vnode *old = swap_vn;
    __atomic_store_n(&swap_vn, NULL, __ATOMIC_RELEASE);
    swap_total_slots = 0;
    swap_used_slots = 0;
    swap_cursor = 0;
    swap_free_refs_locked();
    mutex_unlock(&swap_disk_lock);

    if (old) {
        vnode_put(old);
    }
    return 0;
}
