// FILE: kernel/kheap.c
// Free-list kernel heap allocator backed by PMM pages, with optional KFENCE
// sampling and KASAN left/right red zones + FIFO quarantine.

#include "kasan.h"
#include "kernel.h"
#include "kfence.h"
#include "mm.h"
#include "smp.h"

#define KHEAP_MAGIC       0x764f534845415021UL // "vOSHEAP!"
#define KHEAP_INIT_PAGES  16UL                 // 64 KiB initial pool
#define KHEAP_MIN_SPLIT   32UL

#define KHEAP_STATE_ALLOC 0
#define KHEAP_STATE_FREE  1
#define KHEAP_STATE_QUAR  2

struct heap_block {
    uint64_t magic;
    size_t size; // Payload size in bytes
    uint8_t free; // KHEAP_STATE_ALLOC / FREE / QUAR
    struct heap_block *next;
    struct heap_block *prev;
    size_t req_size; // Requested size (used by KASAN red zones; keeps header 48 bytes)
};
_Static_assert(sizeof(struct heap_block) % 16 == 0, "heap_block must stay 16-byte aligned");

static struct heap_block *heap_head = NULL;
static struct spinlock kheap_lock = SPINLOCK_INIT("kheap");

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
    blk->next = NULL;
    blk->prev = NULL;
    blk->req_size = 0;

    if (!heap_head) {
        heap_head = blk;
    } else {
        struct heap_block *tail = heap_head;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = blk;
        blk->prev = tail;
    }
    kasan_poison_range(blk, sizeof(*blk), KASAN_POISON_LEFT);
    kasan_poison_range(blk + 1, blk->size, KASAN_POISON_FREE);
    return blk;
}

void kheap_init(void)
{
    heap_head = NULL;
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
        struct heap_block *cur = heap_head;
        while (cur) {
            if (cur->magic != KHEAP_MAGIC) {
                spin_unlock(&kheap_lock);
                PANIC("kmalloc: heap corruption at %p", cur);
            }
            if (cur->free == KHEAP_STATE_FREE && cur->size >= size) {
                if (cur->size >= size + sizeof(struct heap_block) + KHEAP_MIN_SPLIT) {
                    struct heap_block *rem =
                        (struct heap_block *)((uint8_t *)(cur + 1) + size);
                    rem->magic = KHEAP_MAGIC;
                    rem->size = cur->size - size - sizeof(struct heap_block);
                    rem->free = KHEAP_STATE_FREE;
                    rem->next = cur->next;
                    rem->prev = cur;
                    rem->req_size = 0;
                    if (cur->next) {
                        cur->next->prev = rem;
                    }
                    cur->next = rem;
                    cur->size = size;
                    kasan_poison_range(rem, sizeof(*rem), KASAN_POISON_LEFT);
                    kasan_poison_range(rem + 1, rem->size, KASAN_POISON_FREE);
                }
                cur->free = KHEAP_STATE_ALLOC;
                cur->req_size = req;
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
            cur = cur->next;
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

static bool blocks_adjacent(struct heap_block *a, struct heap_block *b)
{
    return (uint8_t *)(a + 1) + a->size == (uint8_t *)b;
}

static void free_block_locked(struct heap_block *blk)
{
    blk->free = KHEAP_STATE_FREE;
    blk->req_size = 0;

    // Coalesce with physically adjacent next block.
    if (blk->next && blk->next->free == KHEAP_STATE_FREE && blocks_adjacent(blk, blk->next)) {
        struct heap_block *next = blk->next;
        blk->size += sizeof(struct heap_block) + next->size;
        blk->next = next->next;
        if (next->next) {
            next->next->prev = blk;
        }
    }

    // Coalesce with physically adjacent previous block.
    if (blk->prev && blk->prev->free == KHEAP_STATE_FREE && blocks_adjacent(blk->prev, blk)) {
        struct heap_block *prev = blk->prev;
        prev->size += sizeof(struct heap_block) + blk->size;
        prev->next = blk->next;
        if (blk->next) {
            blk->next->prev = prev;
        }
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
