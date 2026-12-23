// FILE: kernel/pmm.c
// Bitmap-based physical page frame allocator (4 KiB granularity)

#include "kernel.h"
#include "mm.h"
#include "smp.h"

extern char __free_ram[], __free_ram_end[];

// Supports up to 256 MiB of managed physical RAM (65536 pages -> 8 KiB bitmap).
#define PMM_MAX_PAGES 65536UL

static uint8_t page_bitmap[PMM_MAX_PAGES / 8];
static paddr_t ram_base = 0;
static size_t total_pages = 0;
static size_t free_pages_count = 0;
static struct spinlock pmm_lock = SPINLOCK_INIT("pmm");

static inline bool bitmap_test(size_t idx)
{
    return (page_bitmap[idx / 8] & (uint8_t)(1U << (idx % 8))) != 0;
}

static inline void bitmap_set(size_t idx)
{
    page_bitmap[idx / 8] |= (uint8_t)(1U << (idx % 8));
}

static inline void bitmap_clear(size_t idx)
{
    page_bitmap[idx / 8] &= (uint8_t)~(1U << (idx % 8));
}

void pmm_init(void)
{
    paddr_t start = align_up((paddr_t)(uintptr_t)__free_ram, PAGE_SIZE);
    paddr_t end = (paddr_t)(uintptr_t)__free_ram_end & ~(PAGE_SIZE - 1);

    if (end <= start) {
        PANIC("pmm_init: invalid free RAM range %lx..%lx", start, end);
    }

    size_t pages = (size_t)((end - start) / PAGE_SIZE);
    if (pages > PMM_MAX_PAGES) {
        pages = PMM_MAX_PAGES;
    }

    ram_base = start;
    total_pages = pages;
    free_pages_count = pages;
    memset(page_bitmap, 0, sizeof(page_bitmap));
}

paddr_t alloc_pages(size_t count)
{
    if (count == 0) {
        PANIC("alloc_pages: count must be non-zero");
    }

    spin_lock(&pmm_lock);
    if (count > free_pages_count) {
        size_t avail = free_pages_count;
        spin_unlock(&pmm_lock);
        PANIC("alloc_pages: out of memory (requested=%lu, free=%lu)",
              count, avail);
    }

    size_t run_start = 0;
    size_t run_len = 0;

    for (size_t i = 0; i < total_pages; i++) {
        if (!bitmap_test(i)) {
            if (run_len == 0) {
                run_start = i;
            }
            run_len++;
            if (run_len == count) {
                for (size_t j = run_start; j < run_start + count; j++) {
                    bitmap_set(j);
                }
                free_pages_count -= count;
                paddr_t paddr = ram_base + run_start * PAGE_SIZE;
                spin_unlock(&pmm_lock);
                memset((void *)(uintptr_t)paddr, 0, count * PAGE_SIZE);
                return paddr;
            }
        } else {
            run_len = 0;
        }
    }

    spin_unlock(&pmm_lock);
    PANIC("alloc_pages: no contiguous region of %lu pages available", count);
}

paddr_t alloc_page(void)
{
    return alloc_pages(1);
}

void free_pages(paddr_t paddr, size_t count)
{
    if (count == 0) {
        PANIC("free_pages: count must be non-zero");
    }
    if (!is_aligned(paddr, PAGE_SIZE)) {
        PANIC("free_pages: unaligned address %lx", paddr);
    }
    if (paddr < ram_base) {
        PANIC("free_pages: address %lx below managed RAM base %lx", paddr, ram_base);
    }

    size_t start_idx = (size_t)((paddr - ram_base) / PAGE_SIZE);
    if (start_idx + count > total_pages) {
        PANIC("free_pages: range [%lu, %lu) out of bounds (total=%lu)",
              start_idx, start_idx + count, total_pages);
    }

    spin_lock(&pmm_lock);
    for (size_t i = start_idx; i < start_idx + count; i++) {
        if (!bitmap_test(i)) {
            spin_unlock(&pmm_lock);
            PANIC("free_pages: double free at paddr=%lx (page %lu)",
                  ram_base + i * PAGE_SIZE, i);
        }
        bitmap_clear(i);
    }
    free_pages_count += count;
    spin_unlock(&pmm_lock);
}

void free_page(paddr_t paddr)
{
    free_pages(paddr, 1);
}

size_t pmm_total_pages(void)
{
    return total_pages;
}

size_t pmm_free_pages(void)
{
    return free_pages_count;
}
