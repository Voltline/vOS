// FILE: kernel/pmm.c
// Bitmap-based physical page frame allocator (4 KiB granularity)

#include "fdt.h"
#include "kernel.h"
#include "mm.h"
#include "smp.h"

extern char __free_ram[];

// RAM beyond what the kernel maps is left unused.
#define PMM_RAM_LIMIT RAM_MAX_END
// Without a device tree, use only the first 128 MiB, which every supported machine has.
#define PMM_FALLBACK_END (RAM_BASE + 0x8000000UL)

// The bitmap and reference counts live at the start of free RAM, sized for the RAM found.
static uint8_t *page_bitmap;
static uint16_t *page_ref; // Meaningful for allocated pages
static paddr_t managed_start, managed_end;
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

void pmm_init(const uint8_t *dtb)
{
    paddr_t start = align_up((paddr_t)(uintptr_t)__free_ram, PAGE_SIZE);
    paddr_t end = PMM_FALLBACK_END;
    struct fdt_memory mem;
    bool have_dt = fdt_read_memory(dtb, &mem);
    if (have_dt) {
        end = mem.ram_base + mem.ram_size;
        // Start above anything reserved where free RAM begins; ranges further up (such as the
        // DTB) are marked in use once the bitmap exists.
        for (size_t i = 0; i < mem.reserved_count; i++) {
            paddr_t lo = mem.reserved[i].base, hi = lo + mem.reserved[i].size;
            if (hi > start && lo <= start) {
                start = align_up(hi, PAGE_SIZE);
            }
        }
    } else {
        printf("[WARN] pmm: no usable device tree, using 128 MiB of RAM\n");
    }
    if (end > PMM_RAM_LIMIT) {
        end = PMM_RAM_LIMIT;
    }
    end &= ~(PAGE_SIZE - 1);
    if (end <= start + 2 * PAGE_SIZE) {
        PANIC("pmm_init: invalid free RAM range %lx..%lx", start, end);
    }

    size_t pages = (size_t)((end - start) / PAGE_SIZE);
    size_t meta = align_up(pages / 8 + 1 + pages * sizeof(uint16_t), PAGE_SIZE);
    page_bitmap = (uint8_t *)(uintptr_t)start;
    page_ref = (uint16_t *)(uintptr_t)(start + align_up(pages / 8 + 1, 8));
    memset(page_bitmap, 0, meta);

    managed_start = start;
    managed_end = end;
    ram_base = start + meta;
    total_pages = (size_t)((end - ram_base) / PAGE_SIZE);
    free_pages_count = total_pages;

    for (size_t i = 0; have_dt && i < mem.reserved_count; i++) {
        paddr_t lo = mem.reserved[i].base & ~(PAGE_SIZE - 1);
        paddr_t hi = align_up(mem.reserved[i].base + mem.reserved[i].size, PAGE_SIZE);
        if (lo < ram_base && hi > start) {
            PANIC("pmm_init: reserved range %lx..%lx overlaps the page bitmap", lo, hi);
        }
        for (paddr_t pa = lo < ram_base ? ram_base : lo; pa < hi && pa < end; pa += PAGE_SIZE) {
            size_t idx = (size_t)((pa - ram_base) / PAGE_SIZE);
            if (!bitmap_test(idx)) {
                bitmap_set(idx);
                page_ref[idx] = 1;
                free_pages_count--;
            }
        }
    }
}

void pmm_range(paddr_t *start, paddr_t *end)
{
    *start = managed_start;
    *end = managed_end;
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

paddr_t alloc_pages_aligned_try(size_t count, size_t align_bytes)
{
    if (count == 0) {
        return 0;
    }
    if (align_bytes <= PAGE_SIZE) {
        return alloc_pages_try(count);
    }
    if (!is_aligned(align_bytes, PAGE_SIZE) || (align_bytes & (align_bytes - 1)) != 0) {
        PANIC("alloc_pages_aligned_try: invalid alignment %lx", align_bytes);
    }

    size_t align_pages = align_bytes / PAGE_SIZE;
    paddr_t first_pa = align_up(ram_base, align_bytes);
    if (first_pa < ram_base) {
        return 0;
    }
    size_t first_idx = (size_t)((first_pa - ram_base) / PAGE_SIZE);
    size_t start = 0;
    bool found = false;

    spin_lock(&pmm_lock);
    if (count <= free_pages_count && first_idx + count <= total_pages) {
        for (size_t i = first_idx; i + count <= total_pages; i += align_pages) {
            bool ok = true;
            for (size_t j = i; j < i + count; ) {
                if (j % 8 == 0 && j + 8 <= i + count) {
                    if (page_bitmap[j / 8] != 0) {
                        ok = false;
                        break;
                    }
                    j += 8;
                } else {
                    if (bitmap_test(j)) {
                        ok = false;
                        break;
                    }
                    j++;
                }
            }
            if (ok) {
                start = i;
                found = true;
                for (size_t j = start; j < start + count; j++) {
                    bitmap_set(j);
                    page_ref[j] = 1;
                }
                free_pages_count -= count;
                break;
            }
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

paddr_t alloc_huge_page_try(void)
{
    return alloc_pages_aligned_try(HUGE_PAGE_PAGES, HUGE_PAGE_SIZE);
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

// For a page that may be freed meanwhile (a scan without the lock that keeps it): 0 for an
// address that is not an allocated page, instead of a panic.
uint32_t page_refs_racy(paddr_t paddr)
{
    size_t idx = (paddr - ram_base) / PAGE_SIZE;
    if (paddr < ram_base || idx >= total_pages || !is_aligned(paddr, PAGE_SIZE)) {
        return 0;
    }
    return __atomic_load_n(&page_ref[idx], __ATOMIC_ACQUIRE);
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
    if (count == 0) {
        return;
    }
    if (count == 1) {
        free_page(paddr);
        return;
    }
    size_t freed = 0;
    size_t min_idx = total_pages;
    size_t first_idx = page_index(paddr);
    spin_lock(&pmm_lock);
    for (size_t i = 0; i < count; i++) {
        size_t idx = first_idx + i;
        if (idx >= total_pages || !bitmap_test(idx)) {
            PANIC("pmm: %lx is not an allocated page", paddr + i * PAGE_SIZE);
        }
        if (__atomic_sub_fetch(&page_ref[idx], 1, __ATOMIC_ACQ_REL) == 0) {
            bitmap_clear(idx);
            freed++;
            if (idx < min_idx) {
                min_idx = idx;
            }
        }
    }
    free_pages_count += freed;
    if (min_idx < next_free) {
        next_free = min_idx;
    }
    spin_unlock(&pmm_lock);
}

size_t pmm_total_pages(void)
{
    return total_pages;
}

size_t pmm_free_pages(void)
{
    return free_pages_count;
}
