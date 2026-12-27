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

#define PMM_PCP_HIGH  128U
#define PMM_PCP_BATCH 32U

struct pmm_pcp {
    struct spinlock lock;
    size_t count;
    uint64_t alloc_hits;
    uint64_t alloc_misses;
    uint64_t free_hits;
    uint64_t drains;
    size_t pages[PMM_PCP_HIGH];
} __attribute__((aligned(64)));

// The bitmap and reference counts live at the start of free RAM, sized for the RAM found.
static uint8_t *page_bitmap;
static uint16_t *page_ref; // Meaningful for allocated pages
static paddr_t managed_start, managed_end;
static size_t next_free = 0;              // Where to start looking for a single page
static paddr_t ram_base = 0;
static size_t total_pages = 0;
static size_t free_pages_count = 0;
static struct spinlock pmm_lock = SPINLOCK_INIT("pmm");
static struct pmm_pcp pmm_pcp[SMP_MAX_HARTS];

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

    memset(pmm_pcp, 0, sizeof(pmm_pcp));
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        spin_init(&pmm_pcp[h].lock, "pmm_pcp");
    }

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

// Sum of pages currently cached across all per-hart free lists (racy snapshot).
static size_t pmm_pcp_cached_total(void)
{
    size_t total = 0;
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        total += __atomic_load_n(&pmm_pcp[h].count, __ATOMIC_RELAXED);
    }
    return total;
}

// Allocate up to `want` single pages from the global bitmap (caller holds pmm_lock).
// Leaves bitmap bit set and page_ref == 0; caller sets page_ref = 1 for handed-out pages.
static size_t pmm_alloc_global_batch_locked(size_t *out, size_t want)
{
    size_t got = 0;
    if (want == 0 || free_pages_count == 0) {
        return 0;
    }
    if (want > free_pages_count) {
        want = free_pages_count;
    }
    size_t start = next_free;
    for (int pass = 0; pass < 2 && got < want; pass++) {
        size_t lo = (pass == 0) ? start : 0;
        size_t hi = (pass == 0) ? total_pages : start;
        size_t i = lo;
        while (i < hi && got < want) {
            if ((i & 7U) == 0 && page_bitmap[i >> 3] == 0xffU) {
                i += 8;
                continue;
            }
            if ((i & 7U) == 0 && i + 8 <= hi) {
                uint8_t inv = (uint8_t)~page_bitmap[i >> 3];
                while (inv != 0 && got < want) {
                    unsigned bit = (unsigned)__builtin_ctz((unsigned)inv);
                    size_t idx = i + bit;
                    inv &= (uint8_t)(inv - 1U);
                    bitmap_set(idx);
                    page_ref[idx] = 0;
                    out[got++] = idx;
                    next_free = idx + 1;
                }
                i += 8;
                continue;
            }
            if (!bitmap_test(i)) {
                bitmap_set(i);
                page_ref[i] = 0;
                out[got++] = i;
                next_free = i + 1;
            }
            i++;
        }
    }
    if (next_free >= total_pages) {
        next_free = 0;
    }
    __atomic_store_n(&free_pages_count, free_pages_count - got, __ATOMIC_RELAXED);
    return got;
}

// Return a batch of page indices (with page_ref == 0) to the global bitmap.
// Caller must NOT hold any pmm_pcp lock.
static void pmm_return_global_batch(const size_t *idxs, size_t n)
{
    if (n == 0) {
        return;
    }
    size_t min_idx = total_pages;
    spin_lock(&pmm_lock);
    for (size_t i = 0; i < n; i++) {
        size_t idx = idxs[i];
        bitmap_clear(idx);
        if (idx < min_idx) {
            min_idx = idx;
        }
    }
    __atomic_store_n(&free_pages_count, free_pages_count + n, __ATOMIC_RELAXED);
    if (min_idx < next_free) {
        next_free = min_idx;
    }
    spin_unlock(&pmm_lock);
}

// Drain all per-hart free-page caches back to the global bitmap.
// Caller must hold NO locks (pmm_lock or pmm_pcp locks).
static void pmm_drain_all_pcp(void)
{
    size_t tmp[PMM_PCP_BATCH];
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        struct pmm_pcp *pcp = &pmm_pcp[h];
        for (;;) {
            size_t n = 0;
            spin_lock(&pcp->lock);
            size_t c = pcp->count;
            if (c > 0) {
                n = c < PMM_PCP_BATCH ? c : PMM_PCP_BATCH;
                for (size_t i = 0; i < n; i++) {
                    tmp[i] = pcp->pages[--c];
                }
                __atomic_store_n(&pcp->count, c, __ATOMIC_RELAXED);
                pcp->drains++;
            }
            spin_unlock(&pcp->lock);
            if (n == 0) {
                break;
            }
            pmm_return_global_batch(tmp, n);
        }
    }
}

size_t alloc_pages_batch_try(paddr_t *out, size_t count)
{
    if (count == 0) {
        return 0;
    }
    size_t got = 0;
    // Step 1: pop what we can from this hart's cache.
    push_off();
    struct pmm_pcp *pcp = &pmm_pcp[smp_hartid()];
    spin_lock(&pcp->lock);
    size_t c = pcp->count;
    size_t take_pcp = count < c ? count : c;
    for (size_t i = 0; i < take_pcp; i++) {
        size_t idx = pcp->pages[--c];
        __atomic_store_n(&page_ref[idx], 1, __ATOMIC_RELAXED);
        out[got++] = ram_base + idx * PAGE_SIZE;
    }
    if (take_pcp > 0) {
        __atomic_store_n(&pcp->count, c, __ATOMIC_RELAXED);
        pcp->alloc_hits += take_pcp;
    }
    spin_unlock(&pcp->lock);
    pop_off();

    // Step 2: refill from global bitmap in batches (never nesting pcp lock & pmm_lock).
    while (got < count) {
        size_t rem = count - got;
        size_t need = rem > PMM_PCP_BATCH ? PMM_PCP_BATCH : rem;
        size_t want = need + PMM_PCP_BATCH;
        if (want > 64U) {
            want = 64U;
        }
        size_t tmp[64];
        spin_lock(&pmm_lock);
        size_t pulled = pmm_alloc_global_batch_locked(tmp, want);
        spin_unlock(&pmm_lock);

        if (pulled == 0 && pmm_pcp_cached_total() > 0) {
            pmm_drain_all_pcp();
            spin_lock(&pmm_lock);
            pulled = pmm_alloc_global_batch_locked(tmp, want);
            spin_unlock(&pmm_lock);
        }
        if (pulled == 0) {
            break;
        }

        size_t take = pulled < need ? pulled : need;
        for (size_t i = 0; i < take; i++) {
            size_t idx = tmp[i];
            __atomic_store_n(&page_ref[idx], 1, __ATOMIC_RELAXED);
            out[got++] = ram_base + idx * PAGE_SIZE;
        }

        size_t extra = pulled - take;
        size_t overflow_n = 0;
        size_t overflow[64];
        push_off();
        pcp = &pmm_pcp[smp_hartid()];
        spin_lock(&pcp->lock);
        pcp->alloc_misses++;
        c = pcp->count;
        for (size_t i = take; i < pulled; i++) {
            if (c < PMM_PCP_HIGH) {
                pcp->pages[c++] = tmp[i];
            } else {
                overflow[overflow_n++] = tmp[i];
            }
        }
        __atomic_store_n(&pcp->count, c, __ATOMIC_RELAXED);
        spin_unlock(&pcp->lock);
        pop_off();

        if (extra > 0 && overflow_n > 0) {
            pmm_return_global_batch(overflow, overflow_n);
        }
    }

    // Step 3: zero all returned pages outside locks.
    for (size_t i = 0; i < got; i++) {
        memset((void *)(uintptr_t)out[i], 0, PAGE_SIZE);
    }
    return got;
}

paddr_t alloc_pages_try(size_t count)
{
    if (count == 0) {
        return 0;
    }
    if (count == 1) {
        size_t idx = 0;
        bool hit = false;
        push_off();
        struct pmm_pcp *pcp = &pmm_pcp[smp_hartid()];
        spin_lock(&pcp->lock);
        if (pcp->count > 0) {
            size_t c = pcp->count - 1;
            idx = pcp->pages[c];
            __atomic_store_n(&pcp->count, c, __ATOMIC_RELAXED);
            __atomic_store_n(&page_ref[idx], 1, __ATOMIC_RELAXED);
            pcp->alloc_hits++;
            hit = true;
        }
        spin_unlock(&pcp->lock);
        pop_off();
        if (hit) {
            paddr_t paddr = ram_base + idx * PAGE_SIZE;
            memset((void *)(uintptr_t)paddr, 0, PAGE_SIZE);
            return paddr;
        }
        paddr_t pa = 0;
        return alloc_pages_batch_try(&pa, 1) == 1 ? pa : 0;
    }

    size_t start = 0;
    bool found = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        spin_lock(&pmm_lock);
        found = count <= free_pages_count && find_run(0, count, &start);
        if (found) {
            for (size_t i = start; i < start + count; i++) {
                bitmap_set(i);
                page_ref[i] = 1;
            }
            __atomic_store_n(&free_pages_count, free_pages_count - count, __ATOMIC_RELAXED);
        }
        spin_unlock(&pmm_lock);
        if (found || attempt == 1 || pmm_pcp_cached_total() == 0) {
            break;
        }
        pmm_drain_all_pcp();
    }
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

    for (int attempt = 0; attempt < 2; attempt++) {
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
                    __atomic_store_n(&free_pages_count, free_pages_count - count, __ATOMIC_RELAXED);
                    break;
                }
            }
        }
        spin_unlock(&pmm_lock);
        if (found || attempt == 1 || pmm_pcp_cached_total() == 0) {
            break;
        }
        pmm_drain_all_pcp();
    }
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
    uint16_t prev = __atomic_fetch_sub(&page_ref[idx], 1, __ATOMIC_ACQ_REL);
    if (prev == 0) {
        PANIC("pmm: double free %lx", paddr);
    }
    if (prev > 1) {
        return;
    }

    size_t spill[PMM_PCP_BATCH];
    size_t spill_n = 0;
    push_off();
    struct pmm_pcp *pcp = &pmm_pcp[smp_hartid()];
    spin_lock(&pcp->lock);
    size_t c = pcp->count;
    if (c >= PMM_PCP_HIGH) {
        spill_n = PMM_PCP_BATCH;
        for (size_t i = 0; i < spill_n; i++) {
            spill[i] = pcp->pages[--c];
        }
        pcp->drains++;
    }
    pcp->pages[c++] = idx;
    pcp->free_hits++;
    __atomic_store_n(&pcp->count, c, __ATOMIC_RELAXED);
    spin_unlock(&pcp->lock);
    pop_off();

    if (spill_n > 0) {
        pmm_return_global_batch(spill, spill_n);
    }
}

void free_pages_batch(const paddr_t *pages, size_t count)
{
    size_t off = 0;
    while (off < count) {
        size_t chunk = count - off;
        if (chunk > 64U) {
            chunk = 64U;
        }
        size_t dead[64];
        size_t dead_n = 0;
        for (size_t i = 0; i < chunk; i++) {
            paddr_t pa = pages[off + i];
            size_t idx = page_index(pa);
            uint16_t prev = __atomic_fetch_sub(&page_ref[idx], 1, __ATOMIC_ACQ_REL);
            if (prev == 0) {
                PANIC("pmm: double free %lx", pa);
            }
            if (prev == 1) {
                dead[dead_n++] = idx;
            }
        }
        off += chunk;
        if (dead_n == 0) {
            continue;
        }

        size_t overflow[64];
        size_t overflow_n = 0;
        push_off();
        struct pmm_pcp *pcp = &pmm_pcp[smp_hartid()];
        spin_lock(&pcp->lock);
        size_t c = pcp->count;
        for (size_t i = 0; i < dead_n; i++) {
            if (c < PMM_PCP_HIGH) {
                pcp->pages[c++] = dead[i];
                pcp->free_hits++;
            } else {
                overflow[overflow_n++] = dead[i];
            }
        }
        __atomic_store_n(&pcp->count, c, __ATOMIC_RELAXED);
        spin_unlock(&pcp->lock);
        pop_off();

        if (overflow_n > 0) {
            pmm_return_global_batch(overflow, overflow_n);
        }
    }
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
        uint16_t prev = __atomic_fetch_sub(&page_ref[idx], 1, __ATOMIC_ACQ_REL);
        if (prev == 0) {
            PANIC("pmm: double free %lx", paddr + i * PAGE_SIZE);
        }
        if (prev == 1) {
            bitmap_clear(idx);
            freed++;
            if (idx < min_idx) {
                min_idx = idx;
            }
        }
    }
    __atomic_store_n(&free_pages_count, free_pages_count + freed, __ATOMIC_RELAXED);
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
    return __atomic_load_n(&free_pages_count, __ATOMIC_RELAXED) + pmm_pcp_cached_total();
}

bool pmm_free_pages_at_least(size_t min_pages)
{
    if (__atomic_load_n(&free_pages_count, __ATOMIC_RELAXED) >= min_pages) {
        return true;
    }
    return pmm_free_pages() >= min_pages;
}

void pmm_get_pcp_stats(struct pmm_pcp_stats *out)
{
    memset(out, 0, sizeof(*out));
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        out->alloc_hits += __atomic_load_n(&pmm_pcp[h].alloc_hits, __ATOMIC_RELAXED);
        out->alloc_misses += __atomic_load_n(&pmm_pcp[h].alloc_misses, __ATOMIC_RELAXED);
        out->free_hits += __atomic_load_n(&pmm_pcp[h].free_hits, __ATOMIC_RELAXED);
        out->drains += __atomic_load_n(&pmm_pcp[h].drains, __ATOMIC_RELAXED);
        out->cached_pages += __atomic_load_n(&pmm_pcp[h].count, __ATOMIC_RELAXED);
    }
}
