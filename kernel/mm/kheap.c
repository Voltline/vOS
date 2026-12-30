// FILE: kernel/kheap.c
// Free-list kernel heap allocator backed by PMM pages, with optional KFENCE
// sampling and KASAN left/right red zones + FIFO quarantine.
//
// Every block is on the block list (next/prev), which splitting and coalescing use; free
// blocks are also on one of 64 free lists binned by the highest set bit of their size, so an
// allocation looks only at free blocks of about the right size, not at every live one.
//
// The heap grows in chunks of pages. A block never merges across the start of a chunk, so once
// everything in a chunk is freed, the chunk is one free block again. When more than
// KHEAP_TRIM_BYTES of the heap is free, such chunks go back to the page allocator until
// KHEAP_KEEP_BYTES is left, so that a buffer allocated and freed in a loop keeps its chunk.

#include "kasan.h"
#include "kernel.h"
#include "kfence.h"
#include "mm.h"
#include "smp.h"

#define KHEAP_MAGIC       0x764f534845415021UL // "vOSHEAP!"
#define KHEAP_INIT_PAGES  16UL                 // 64 KiB initial pool
#define KHEAP_MIN_SPLIT   32UL
#define KHEAP_KEEP_BYTES  (256UL * 1024UL)  // Free heap kept back when trimming
#define KHEAP_TRIM_BYTES  (1024UL * 1024UL) // Free heap that starts a trim

#define KHEAP_STATE_ALLOC 0
#define KHEAP_STATE_FREE  1
#define KHEAP_STATE_QUAR  2

struct heap_block {
    uint64_t magic;
    size_t size; // Payload size in bytes
    uint8_t free; // KHEAP_STATE_ALLOC / FREE / QUAR
    uint8_t chunk_start; // First block of the pages one heap_grow() took
    struct heap_block *next;
    struct heap_block *prev;
    size_t req_size; // Requested size (used by KASAN red zones)
    struct heap_block *fnext, *fprev; // In its free list, while free
};
_Static_assert(sizeof(struct heap_block) % 16 == 0, "heap_block must stay 16-byte aligned");

static struct heap_block *heap_head = NULL;
static struct heap_block *heap_tail = NULL;
static struct spinlock kheap_lock = SPINLOCK_INIT("kheap");

#define KHEAP_BINS 64
static struct heap_block *bins[KHEAP_BINS];
static uint64_t bin_map; // Bit b: bins[b] is not empty
static size_t free_bytes; // Payload bytes of all free blocks
static size_t heap_pages; // Pages the heap holds now
// A trim that finds free memory but no whole chunk raises this, so that the frees after it do
// not each scan again; allocations bring it back down.
static size_t trim_at = 1024UL * 1024UL;

static unsigned bin_of(size_t size)
{
    return 63U - (unsigned)__builtin_clzl(size);
}

static void free_insert(struct heap_block *blk)
{
    unsigned b = bin_of(blk->size);
    blk->fprev = NULL;
    blk->fnext = bins[b];
    if (blk->fnext) {
        blk->fnext->fprev = blk;
    }
    bins[b] = blk;
    bin_map |= 1UL << b;
    free_bytes += blk->size;
}

static void free_remove(struct heap_block *blk)
{
    unsigned b = bin_of(blk->size);
    if (blk->fprev) {
        blk->fprev->fnext = blk->fnext;
    } else {
        bins[b] = blk->fnext;
    }
    if (blk->fnext) {
        blk->fnext->fprev = blk->fprev;
    }
    if (!bins[b]) {
        bin_map &= ~(1UL << b);
    }
    free_bytes -= blk->size;
}

// A free block of at least `size` bytes, or NULL
static struct heap_block *find_free(size_t size)
{
    unsigned b = bin_of(size);
    for (struct heap_block *cur = bins[b]; cur; cur = cur->fnext) {
        if (cur->size >= size) {
            return cur;
        }
    }
    uint64_t above = b >= 63 ? 0 : bin_map & ~((2UL << b) - 1);
    return above ? bins[__builtin_ctzl(above)] : NULL; // Any block there is big enough
}

#ifdef CONFIG_KASAN
#define KASAN_QUARANTINE_CAP       256UL
#define KASAN_QUARANTINE_MAX_BYTES (1024UL * 1024UL)

static struct heap_block *quarantine_ring[KASAN_QUARANTINE_CAP];
static size_t q_head = 0;
static size_t q_tail = 0;
static size_t q_count = 0;
static size_t q_bytes = 0;

size_t kheap_quarantine_count(void)
{
    spin_lock(&kheap_lock);
    size_t c = q_count;
    spin_unlock(&kheap_lock);
    return c;
}
#endif

static struct heap_block *heap_grow(size_t min_bytes)
{
    size_t total = align_up(min_bytes + sizeof(struct heap_block), PAGE_SIZE);
    size_t pages = total / PAGE_SIZE;
    if (pages < KHEAP_INIT_PAGES) {
        pages = KHEAP_INIT_PAGES;
    }

    paddr_t mem = alloc_pages(pages);
    struct heap_block *blk = (struct heap_block *)(uintptr_t)mem;
    blk->magic = KHEAP_MAGIC;
    blk->size = pages * PAGE_SIZE - sizeof(struct heap_block);
    blk->free = KHEAP_STATE_FREE;
    blk->chunk_start = 1;
    blk->next = NULL;
    blk->prev = NULL;
    blk->req_size = 0;
    heap_pages += pages;

    if (!heap_head) {
        heap_head = blk;
    } else {
        heap_tail->next = blk;
        blk->prev = heap_tail;
    }
    heap_tail = blk;
    free_insert(blk);
    kasan_poison_range(blk, sizeof(*blk), KASAN_POISON_LEFT);
    kasan_poison_range(blk + 1, blk->size, KASAN_POISON_FREE);
    return blk;
}

void kheap_init(void)
{
    heap_head = NULL;
    heap_tail = NULL;
    bin_map = 0;
    free_bytes = 0;
    heap_pages = 0;
    trim_at = KHEAP_TRIM_BYTES;
    memset(bins, 0, sizeof(bins));
#ifdef CONFIG_KASAN
    q_head = 0;
    q_tail = 0;
    q_count = 0;
    q_bytes = 0;
#endif
    heap_grow(KHEAP_INIT_PAGES * PAGE_SIZE);
}

void *kmalloc(size_t size)
{
    if (size == 0) {
        return NULL;
    }
    void *kf = kfence_alloc(size, (uintptr_t)__builtin_return_address(0));
    if (kf) {
        return kf;
    }
    size_t req = size;
#ifdef CONFIG_KASAN
    size = align_up(size, 16) + KASAN_REDZONE_SIZE;
#else
    size = align_up(size, 16);
#endif

    spin_lock(&kheap_lock);
    for (int attempt = 0; attempt < 2; attempt++) {
        struct heap_block *cur = find_free(size);
        if (cur) {
            if (cur->magic != KHEAP_MAGIC || cur->free != KHEAP_STATE_FREE) {
                spin_unlock(&kheap_lock);
                PANIC("kmalloc: heap corruption at %p", cur);
            }
            free_remove(cur);
            {
                if (cur->size >= size + sizeof(struct heap_block) + KHEAP_MIN_SPLIT) {
                    struct heap_block *rem =
                        (struct heap_block *)((uint8_t *)(cur + 1) + size);
                    rem->magic = KHEAP_MAGIC;
                    rem->size = cur->size - size - sizeof(struct heap_block);
                    rem->free = KHEAP_STATE_FREE;
                    rem->chunk_start = 0;
                    rem->next = cur->next;
                    rem->prev = cur;
                    rem->req_size = 0;
                    if (cur->next) {
                        cur->next->prev = rem;
                    } else {
                        heap_tail = rem;
                    }
                    cur->next = rem;
                    cur->size = size;
                    free_insert(rem);
                    kasan_poison_range(rem, sizeof(*rem), KASAN_POISON_LEFT);
                    kasan_poison_range(rem + 1, rem->size, KASAN_POISON_FREE);
                }
                cur->free = KHEAP_STATE_ALLOC;
                cur->req_size = req;
                if (trim_at > KHEAP_TRIM_BYTES && free_bytes + KHEAP_TRIM_BYTES / 4 < trim_at) {
                    trim_at = free_bytes + KHEAP_TRIM_BYTES / 4 > KHEAP_TRIM_BYTES ? free_bytes + KHEAP_TRIM_BYTES / 4
                                                                                     : KHEAP_TRIM_BYTES;
                }
                void *ret = (void *)(cur + 1);
                kasan_poison_range(cur, sizeof(*cur), KASAN_POISON_LEFT);
                kasan_unpoison_range(ret, req);
#ifdef CONFIG_KASAN
                size_t tail_off = align_up(req, 8UL);
                if (tail_off < cur->size) {
                    kasan_poison_range((uint8_t *)ret + tail_off, cur->size - tail_off, KASAN_POISON_RIGHT);
                }
#endif
                spin_unlock(&kheap_lock);
                return ret;
            }
        }
        heap_grow(size);
    }

    spin_unlock(&kheap_lock);
    PANIC("kmalloc: failed to allocate %lu bytes", size);
}

void *kzalloc(size_t size)
{
    void *ptr = kmalloc(size);
    if (ptr) {
        memset(ptr, 0, size);
    }
    return ptr;
}

// Whether b continues a in the same chunk, so the two may merge
static bool blocks_adjacent(struct heap_block *a, struct heap_block *b)
{
    return !b->chunk_start && (uint8_t *)(a + 1) + a->size == (uint8_t *)b;
}

// Give a free block's pages back if it is a whole chunk
static void release_chunk_locked(struct heap_block *blk)
{
    size_t bytes = sizeof(struct heap_block) + blk->size;
    if (!blk->chunk_start || (blk->next && !blk->next->chunk_start) || bytes % PAGE_SIZE != 0) {
        return;
    }
    free_remove(blk);
    if (blk->prev) {
        blk->prev->next = blk->next;
    } else {
        heap_head = blk->next;
    }
    if (blk->next) {
        blk->next->prev = blk->prev;
    } else {
        heap_tail = blk->prev;
    }
    blk->magic = 0;
    heap_pages -= bytes / PAGE_SIZE;
    kasan_unpoison_range(blk, bytes);
    free_pages((paddr_t)(uintptr_t)blk, bytes / PAGE_SIZE);
}

// Return whole free chunks until KHEAP_KEEP_BYTES is left. A chunk is at least KHEAP_INIT_PAGES,
// so only the bins of blocks that large can hold one.
static void trim_locked(void)
{
    for (unsigned b = KHEAP_BINS - 1; b >= bin_of(KHEAP_INIT_PAGES * PAGE_SIZE - sizeof(struct heap_block)); b--) {
        struct heap_block *cur = bins[b];
        while (cur && free_bytes > KHEAP_KEEP_BYTES + cur->size) {
            struct heap_block *next = cur->fnext;
            release_chunk_locked(cur);
            cur = next;
        }
    }
}

size_t kheap_pages(void)
{
    return __atomic_load_n(&heap_pages, __ATOMIC_RELAXED);
}

static void free_block_locked(struct heap_block *blk)
{
    blk->free = KHEAP_STATE_FREE;
    blk->req_size = 0;

    // Coalesce with physically adjacent next block.
    if (blk->next && blk->next->free == KHEAP_STATE_FREE && blocks_adjacent(blk, blk->next)) {
        struct heap_block *next = blk->next;
        free_remove(next);
        blk->size += sizeof(struct heap_block) + next->size;
        blk->next = next->next;
        if (next->next) {
            next->next->prev = blk;
        } else {
            heap_tail = blk;
        }
    }

    // Coalesce with physically adjacent previous block.
    if (blk->prev && blk->prev->free == KHEAP_STATE_FREE && blocks_adjacent(blk->prev, blk)) {
        struct heap_block *prev = blk->prev;
        free_remove(prev);
        prev->size += sizeof(struct heap_block) + blk->size;
        prev->next = blk->next;
        if (blk->next) {
            blk->next->prev = prev;
        } else {
            heap_tail = prev;
        }
        blk = prev;
    }
    free_insert(blk);
    if (free_bytes > trim_at) {
        trim_locked();
        trim_at = free_bytes + KHEAP_TRIM_BYTES / 4 > KHEAP_TRIM_BYTES ? free_bytes + KHEAP_TRIM_BYTES / 4
                                                                         : KHEAP_TRIM_BYTES;
    }
}

void kfree(void *ptr)
{
    if (!ptr) {
        return;
    }
    if (kfence_is_addr(ptr)) {
        kfence_free(ptr, (uintptr_t)__builtin_return_address(0));
        return;
    }

    spin_lock(&kheap_lock);
    struct heap_block *blk = ((struct heap_block *)ptr) - 1;
    if (blk->magic != KHEAP_MAGIC) {
        spin_unlock(&kheap_lock);
        PANIC("kfree: invalid pointer or corrupted block %p", ptr);
    }
    if (blk->free != KHEAP_STATE_ALLOC) {
        spin_unlock(&kheap_lock);
        PANIC("kfree: double free at %p", ptr);
    }

#ifdef CONFIG_KASAN
    kasan_poison_range(ptr, blk->size, KASAN_POISON_FREE);
    blk->free = KHEAP_STATE_QUAR;
    quarantine_ring[q_tail] = blk;
    q_tail = (q_tail + 1UL) % KASAN_QUARANTINE_CAP;
    q_count++;
    q_bytes += blk->size;
    while (q_count >= KASAN_QUARANTINE_CAP || q_bytes > KASAN_QUARANTINE_MAX_BYTES) {
        struct heap_block *old = quarantine_ring[q_head];
        q_head = (q_head + 1UL) % KASAN_QUARANTINE_CAP;
        q_count--;
        q_bytes -= old->size;
        free_block_locked(old);
    }
#else
    free_block_locked(blk);
#endif
    spin_unlock(&kheap_lock);
}
