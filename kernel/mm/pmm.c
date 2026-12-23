// FILE: kernel/pmm.c
// Bitmap-based physical page frame allocator (4 KiB granularity)

#include "kernel.h"
#include "mm.h"
#include "smp.h"

extern char __free_ram[], __free_ram_end[];

// Supports up to 256 MiB of managed physical RAM (65536 pages -> 8 KiB bitmap).
#define PMM_MAX_PAGES 65536UL

static uint8_t page_bitmap[PMM_MAX_PAGES / 8];
static uint16_t page_ref[PMM_MAX_PAGES]; // Meaningful for allocated pages
static size_t next_free = 0;              // Where to start looking for a single page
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

// Find `count` consecutive free pages, starting the search at `from`.
static bool find_run(size_t from, size_t count, size_t *out)
{
    size_t run = 0;
    for (size_t i = from; i < total_pages; i++) {
        if (run == 0 && i % 8 == 0 && page_bitmap[i / 8] == 0xff) {
            i += 7;
            continue;
        }
        run = bitmap_test(i) ? 0 : run + 1;
        if (run == count) {
            *out = i + 1 - count;
            return true;
        }
    }
    return false;
}

paddr_t alloc_pages_try(size_t count)
{
    size_t start = 0;
    spin_lock(&pmm_lock);
    bool found = count > 0 && count <= free_pages_count &&
                 ((count == 1 && find_run(next_free, 1, &start)) || find_run(0, count, &start));
    if (found) {
        for (size_t i = start; i < start + count; i++) {
            bitmap_set(i);
            page_ref[i] = 1;
        }
        free_pages_count -= count;
        if (count == 1) {
            next_free = start + 1;
        }
    }
    spin_unlock(&pmm_lock);
    if (!found) {
        return 0;
    }
    paddr_t paddr = ram_base + start * PAGE_SIZE;
    memset((void *)(uintptr_t)paddr, 0, count * PAGE_SIZE);
    return paddr;
}

paddr_t alloc_pages(size_t count)
{
    paddr_t paddr = alloc_pages_try(count);
    if (paddr == 0) {
        PANIC("alloc_pages: out of memory (requested=%lu, free=%lu)", count, free_pages_count);
    }
    return paddr;
}

paddr_t alloc_page(void)
{
    return alloc_pages(1);
}

static size_t page_index(paddr_t paddr)
{
    size_t idx = (paddr - ram_base) / PAGE_SIZE;
    if (paddr < ram_base || idx >= total_pages || !is_aligned(paddr, PAGE_SIZE) || !bitmap_test(idx)) {
        PANIC("pmm: %lx is not an allocated page", paddr);
    }
    return idx;
}

void page_get(paddr_t paddr)
{
    __atomic_fetch_add(&page_ref[page_index(paddr)], 1, __ATOMIC_RELAXED);
}

uint32_t page_refs(paddr_t paddr)
{
    return __atomic_load_n(&page_ref[page_index(paddr)], __ATOMIC_ACQUIRE);
}

void free_page(paddr_t paddr)
{
    size_t idx = page_index(paddr);
    if (__atomic_sub_fetch(&page_ref[idx], 1, __ATOMIC_ACQ_REL) > 0) {
        return;
    }
    spin_lock(&pmm_lock);
    bitmap_clear(idx);
    free_pages_count++;
    if (idx < next_free) {
        next_free = idx;
    }
    spin_unlock(&pmm_lock);
}

void free_pages(paddr_t paddr, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free_page(paddr + i * PAGE_SIZE);
    }
}

size_t pmm_total_pages(void)
{
    return total_pages;
}

size_t pmm_free_pages(void)
{
    return free_pages_count;
}
