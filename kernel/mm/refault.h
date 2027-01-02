// A bounded second chance for anonymous pages just restored from swap.
// Hints are private to one mm and accessed under its lock. Collisions
// discard a hint. They cannot transfer protection to another address.
#pragma once

#define REFAULT_BUCKETS 16U
#define REFAULT_WINDOW_MS 250U       // Default; `refault_window_ms N` in /proc/vos/mm changes it (0: off)
#define REFAULT_WINDOW_MAX_MS 10000U
#define REFAULT_SPAN (64UL * PAGE_SIZE)

struct refault_bucket {
    uint64_t region;
    uint64_t bits;
    uint64_t until;
};

struct refault_cache {
    struct refault_bucket buckets[REFAULT_BUCKETS];
};

static inline void refault_record(struct refault_cache *cache, vaddr_t va, uint64_t now, uint64_t window_ns)
{
    if (window_ns == 0) return;
    uint64_t region = va / REFAULT_SPAN;
    struct refault_bucket *b = &cache->buckets[region % REFAULT_BUCKETS];
    // Do not renew older neighbours every time the region faults.
    if (b->region != region || now >= b->until) {
        *b = (struct refault_bucket){.region = region, .until = now + window_ns};
    }
    b->bits |= 1ULL << ((va / PAGE_SIZE) % 64);
}

static inline bool refault_recent(const struct refault_cache *cache, vaddr_t va, uint64_t now)
{
    uint64_t region = va / REFAULT_SPAN;
    const struct refault_bucket *b = &cache->buckets[region % REFAULT_BUCKETS];
    return now < b->until && b->region == region && (b->bits & (1ULL << ((va / PAGE_SIZE) % 64)));
}

static inline void refault_forget(struct refault_cache *cache, vaddr_t from, vaddr_t to)
{
    // An address reused after munmap or MADV_DONTNEED must start fresh.
    for (unsigned i = 0; i < REFAULT_BUCKETS; i++) {
        struct refault_bucket *b = &cache->buckets[i];
        vaddr_t base = b->region * REFAULT_SPAN;
        if (base < to && base + REFAULT_SPAN > from) b->bits = 0;
    }
}
