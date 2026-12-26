// FILE: kernel/kheap.c
// Free-list kernel heap allocator backed by PMM pages

#include "kernel.h"
#include "kfence.h"
#include "mm.h"
#include "smp.h"

#define KHEAP_MAGIC       0x764f534845415021UL // "vOSHEAP!"
#define KHEAP_INIT_PAGES  16UL                 // 64 KiB initial pool
#define KHEAP_MIN_SPLIT   32UL

struct heap_block {
    uint64_t magic;
    size_t size; // Payload size in bytes
    bool free;
    struct heap_block *next;
    struct heap_block *prev;
    uint64_t pad; // Keep header a multiple of 16 bytes so returned pointers are 16-byte aligned
};
_Static_assert(sizeof(struct heap_block) % 16 == 0, "heap_block must stay 16-byte aligned");

static struct heap_block *heap_head = NULL;
static struct spinlock kheap_lock = SPINLOCK_INIT("kheap");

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
    blk->free = true;
    blk->next = NULL;
    blk->prev = NULL;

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
    return blk;
}

void kheap_init(void)
{
    heap_head = NULL;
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
    size = align_up(size, 16);

    spin_lock(&kheap_lock);
    for (int attempt = 0; attempt < 2; attempt++) {
        struct heap_block *cur = heap_head;
        while (cur) {
            if (cur->magic != KHEAP_MAGIC) {
                spin_unlock(&kheap_lock);
                PANIC("kmalloc: heap corruption at %p", cur);
            }
            if (cur->free && cur->size >= size) {
                if (cur->size >= size + sizeof(struct heap_block) + KHEAP_MIN_SPLIT) {
                    struct heap_block *rem =
                        (struct heap_block *)((uint8_t *)(cur + 1) + size);
                    rem->magic = KHEAP_MAGIC;
                    rem->size = cur->size - size - sizeof(struct heap_block);
                    rem->free = true;
                    rem->next = cur->next;
                    rem->prev = cur;
                    if (cur->next) {
                        cur->next->prev = rem;
                    }
                    cur->next = rem;
                    cur->size = size;
                }
                cur->free = false;
                void *ret = (void *)(cur + 1);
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
    if (blk->free) {
        spin_unlock(&kheap_lock);
        PANIC("kfree: double free at %p", ptr);
    }

    blk->free = true;

    // Coalesce with physically adjacent next block.
    if (blk->next && blk->next->free && blocks_adjacent(blk, blk->next)) {
        struct heap_block *next = blk->next;
        blk->size += sizeof(struct heap_block) + next->size;
        blk->next = next->next;
        if (next->next) {
            next->next->prev = blk;
        }
    }

    // Coalesce with physically adjacent previous block.
    if (blk->prev && blk->prev->free && blocks_adjacent(blk->prev, blk)) {
        struct heap_block *prev = blk->prev;
        prev->size += sizeof(struct heap_block) + blk->size;
        prev->next = blk->next;
        if (blk->next) {
            blk->next->prev = prev;
        }
    }
    spin_unlock(&kheap_lock);
}
