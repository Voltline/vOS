// FILE: kernel/fs/vfs.c
// Virtual file system: path walking, permissions, mounts, and open files

#include "epoll.h"
#include "vfs.h"
#include "vfs_disk.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "syscall.h"

#define NLINK_MAX 65000U

// ===== Lock Hierarchy =====
// Level 1: ns_lock (writer-preferring sleeping rwsem for namespace & mount tree)
// Level 2: vn->lock (per-vnode sleeping mutex with trylock for file data & metadata)
// Level 3: disk_lock (re-entrant backend mutex inside vfs_disk.c)
// Level 4: leaf spinlocks (dcache_lock, page_cache_lock; never sleep, never call Levels 1-3)

struct vfs_rwsem {
    struct spinlock guard;
    int readers;
    int writer;
    int waiters; // Waiting writers (gives writers preference to avoid starvation)
    struct process *volatile owner; // The writer, compared but never followed (it may have exited)
};

// A writer holds ns_lock for tens of microseconds, less than a sleep and a wakeup cost. Two harts
// that created files at once spent most of their time on those, getting less done together than
// one hart alone, so a thread that finds a running writer holding it waits on its hart first.
static bool rwsem_spin(struct vfs_rwsem *rw)
{
    spin_unlock(&rw->guard);
    bool freed = proc_spin_on_owner(&rw->writer, &rw->owner);
    spin_lock(&rw->guard);
    return freed;
}

static void rwsem_read_lock(struct vfs_rwsem *rw)
{
    spin_lock(&rw->guard);
    while (rw->writer || rw->waiters > 0) {
        if (rw->writer && rwsem_spin(rw)) {
            continue;
        }
        // The spin let go of the guard: look again before sleeping, or an unlock in between,
        // which found nobody asleep to wake, would be missed for good.
        if (rw->writer || rw->waiters > 0) {
            proc_sleep(&rw->readers, &rw->guard, 0, false);
        }
    }
    rw->readers++;
    spin_unlock(&rw->guard);
}

static void rwsem_read_unlock(struct vfs_rwsem *rw)
{
    spin_lock(&rw->guard);
    bool wake = (--rw->readers == 0 && rw->waiters > 0);
    spin_unlock(&rw->guard);
    if (wake) {
        proc_wakeup_one(&rw->waiters);
    }
}

static void rwsem_write_lock(struct vfs_rwsem *rw)
{
    spin_lock(&rw->guard);
    rw->waiters++;
    while (rw->writer || rw->readers > 0) {
        if (rw->writer && rwsem_spin(rw)) {
            continue;
        }
        if (rw->writer || rw->readers > 0) { // As in rwsem_read_lock
            proc_sleep(&rw->waiters, &rw->guard, 0, false);
        }
    }
    rw->waiters--;
    rw->writer = 1;
    rw->owner = proc_current();
    spin_unlock(&rw->guard);
}

// Only one waiting writer is woken: it takes the lock or, if another thread took it first, sleeps
// again until that one's unlock wakes the next. Readers are woken all at once.
static void rwsem_write_unlock(struct vfs_rwsem *rw)
{
    spin_lock(&rw->guard);
    rw->writer = 0;
    rw->owner = NULL;
    bool wake_writers = rw->waiters > 0;
    spin_unlock(&rw->guard);
    if (wake_writers) {
        proc_wakeup_one(&rw->waiters);
    } else {
        proc_wakeup(&rw->readers);
    }
}

static void vfs_mutex_init(struct vfs_mutex *m)
{
    spin_init(&m->guard, "vnode");
    m->locked = 0;
    m->reclaim_want = 0;
    m->owner = NULL;
}

void vfs_mutex_lock(struct vfs_mutex *m)
{
    spin_lock(&m->guard);
    while (m->locked) {
        spin_unlock(&m->guard);
        bool freed = proc_spin_on_owner(&m->locked, &m->owner);
        spin_lock(&m->guard);
        if (freed) {
            continue;
        }
        if (m->locked) {
            // Not on `m`: a vnode's lock is its first member, and the objects that start with a
            // vnode (eventfd, epoll, ports...) sleep on their own address, so the one woken
            // below could be one of their waiters instead of this one.
            proc_sleep((const void *)(uintptr_t)&m->locked, &m->guard, 0, false);
        }
    }
    m->locked = 1;
    m->owner = proc_current();
    spin_unlock(&m->guard);
}

static bool vfs_mutex_trylock(struct vfs_mutex *m)
{
    spin_lock(&m->guard);
    bool ok = !m->locked;
    if (ok) {
        m->locked = 1;
        m->owner = proc_current();
    }
    spin_unlock(&m->guard);
    return ok;
}

static size_t reclaim_from_locked(struct vnode *vn, size_t target, size_t avoid);

void vfs_mutex_unlock(struct vfs_mutex *m)
{
    // Reclaim found this vnode's lock busy and asked its holder (us) to free pages: a reader
    // that holds it for each read would otherwise never let reclaim in.
    uint32_t want = __atomic_exchange_n(&m->reclaim_want, 0, __ATOMIC_ACQ_REL);
    if (want) {
        struct vnode *vn = (struct vnode *)(void *)((char *)m - __builtin_offsetof(struct vnode, lock));
        reclaim_from_locked(vn, want, (size_t)-1);
        proc_wakeup(&m->reclaim_want);
    }
    spin_lock(&m->guard);
    m->locked = 0;
    m->owner = NULL;
    spin_unlock(&m->guard);
    proc_wakeup_one((const void *)(uintptr_t)&m->locked);
}

static struct vfs_rwsem ns_lock = {.guard = SPINLOCK_INIT("vfs_ns")};

// ns_lock is re-entrant for the thread that holds it. Path lookup runs under it and may follow a
// procfs link (/proc/<pid>/cwd, /proc/<pid>/fd/N) whose text vfs_dir_path() builds, taking it
// again: as a writer that waited on itself, and as a reader it queued behind a waiting writer.
// A nested acquisition only counts. (Taking it for writing while holding it for reading is
// still a deadlock, and nothing does that.)
static void ns_read_lock(void)
{
    struct process *p = proc_current();
    if (p && p->ns_depth++ > 0) {
        return;
    }
    rwsem_read_lock(&ns_lock);
    if (p) {
        p->ns_write = false;
    }
}

static void ns_read_unlock(void)
{
    struct process *p = proc_current();
    if (p && --p->ns_depth > 0) {
        return;
    }
    if (p && p->ns_write) {
        p->ns_write = false;
        rwsem_write_unlock(&ns_lock); // The outermost acquisition was for writing
        return;
    }
    rwsem_read_unlock(&ns_lock);
}

static void ns_write_lock(void)
{
    struct process *p = proc_current();
    if (p && p->ns_depth > 0 && p->ns_write) {
        p->ns_depth++;
        return;
    }
    rwsem_write_lock(&ns_lock);
    if (p) {
        p->ns_depth++;
        p->ns_write = true;
    }
}

static void ns_write_unlock(void)
{
    ns_read_unlock(); // Undoes whichever the outermost was
}

// Wait until every path walk that is running now has finished. A driver that takes a node out of
// its directory calls this before dropping the reference that kept the node alive, because a walk
// that found the node earlier takes its own reference only at its end.
void vfs_lookup_barrier(void)
{
    ns_write_lock();
    ns_write_unlock();
}
static struct spinlock page_cache_lock = SPINLOCK_INIT("vfs_pcache");
static struct vnode *root_vnode = NULL;

static size_t str_len(const char *s);

// ===== Dentry cache (Level 4 leaf spinlock) =====

#define DCACHE_BUCKETS  512U
#define DCACHE_SIZE     1024U
#define DCACHE_NAME_MAX 64U

struct dcache_entry {
    struct vnode *dir;
    struct vnode *vn;
    uint32_t dev;
    uint32_t fsid;
    uint32_t last_used;
    uint16_t name_len;
    bool valid;
    int32_t next; // Hash bucket chain index (-1 = end)
    char name[DCACHE_NAME_MAX];
};

static struct spinlock dcache_lock = SPINLOCK_INIT("vfs_dcache");
static struct dcache_entry dcache_pool[DCACHE_SIZE];
static int32_t dcache_buckets[DCACHE_BUCKETS];
static int32_t dcache_free_head = -1;
static uint32_t dcache_evict_hand = 0;
static bool dcache_inited = false;
static uint32_t dcache_clock = 0;
static uint64_t dcache_hits = 0;
static uint64_t dcache_misses = 0;
static uint64_t dcache_entries = 0;
static uint64_t dcache_invalidations = 0;

static void dcache_push_free_locked(int32_t idx)
{
    dcache_pool[idx].valid = false;
    dcache_pool[idx].next = dcache_free_head;
    dcache_free_head = idx;
}

static void dcache_init_locked(void)
{
    if (dcache_inited) {
        return;
    }
    for (uint32_t i = 0; i < DCACHE_BUCKETS; i++) {
        dcache_buckets[i] = -1;
    }
    dcache_free_head = -1;
    for (int32_t i = (int32_t)DCACHE_SIZE - 1; i >= 0; i--) {
        dcache_push_free_locked(i);
    }
    dcache_evict_hand = 0;
    dcache_inited = true;
}

static uint32_t dcache_hash(const struct vnode *dir, const char *name, size_t len)
{
    uint64_t h = (uint64_t)(uintptr_t)dir * 11400714819323198485ULL;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ (uint8_t)name[i]) * 1099511628211ULL;
    }
    return (uint32_t)((h ^ (h >> 32)) % DCACHE_BUCKETS);
}

static void dcache_unlink_locked(uint32_t bucket, int32_t idx)
{
    int32_t *pp = &dcache_buckets[bucket];
    while (*pp >= 0) {
        if (*pp == idx) {
            *pp = dcache_pool[idx].next;
            dcache_pool[idx].next = -1;
            return;
        }
        pp = &dcache_pool[*pp].next;
    }
}

static struct vnode *dcache_lookup(struct vnode *dir, const char *name, size_t len)
{
    if (len == 0 || len >= DCACHE_NAME_MAX) {
        return NULL;
    }
    spin_lock(&dcache_lock);
    dcache_init_locked();
    uint32_t b = dcache_hash(dir, name, len);
    for (int32_t idx = dcache_buckets[b]; idx >= 0; idx = dcache_pool[idx].next) {
        struct dcache_entry *e = &dcache_pool[idx];
        if (e->valid && e->dir == dir && e->name_len == len &&
            strcmp(e->name, name) == 0) {
            e->last_used = ++dcache_clock;
            dcache_hits++;
            struct vnode *vn = e->vn;
            spin_unlock(&dcache_lock);
            return vn;
        }
    }
    dcache_misses++;
    spin_unlock(&dcache_lock);
    return NULL;
}

static void dcache_insert(struct vnode *dir, const char *name, size_t len, struct vnode *vn)
{
    if (!vn || len == 0 || len >= DCACHE_NAME_MAX) {
        return;
    }
    spin_lock(&dcache_lock);
    dcache_init_locked();
    uint32_t b = dcache_hash(dir, name, len);
    for (int32_t idx = dcache_buckets[b]; idx >= 0; idx = dcache_pool[idx].next) {
        struct dcache_entry *e = &dcache_pool[idx];
        if (e->valid && e->dir == dir && e->name_len == len && strcmp(e->name, name) == 0) {
            e->vn = vn;
            e->dev = vn->dev;
            e->fsid = vn->fsid;
            e->last_used = ++dcache_clock;
            spin_unlock(&dcache_lock);
            return;
        }
    }
    // Pop a free slot in O(1), or pick the oldest slot in a 16-entry clock window.
    int32_t victim = 0;
    if (dcache_free_head >= 0) {
        victim = dcache_free_head;
        dcache_free_head = dcache_pool[victim].next;
        dcache_pool[victim].next = -1;
        dcache_entries++;
    } else {
        uint32_t start = dcache_evict_hand;
        victim = (int32_t)start;
        uint32_t oldest = dcache_pool[start].last_used;
        for (uint32_t k = 1; k < 16U; k++) {
            uint32_t idx = (start + k) % DCACHE_SIZE;
            if ((int32_t)(dcache_pool[idx].last_used - oldest) < 0) {
                oldest = dcache_pool[idx].last_used;
                victim = (int32_t)idx;
            }
        }
        dcache_evict_hand = (start + 16U) % DCACHE_SIZE;
        uint32_t old_b = dcache_hash(dcache_pool[victim].dir, dcache_pool[victim].name,
                                     dcache_pool[victim].name_len);
        dcache_unlink_locked(old_b, victim);
    }
    struct dcache_entry *e = &dcache_pool[victim];
    e->dir = dir;
    e->vn = vn;
    e->dev = vn->dev;
    e->fsid = vn->fsid;
    e->last_used = ++dcache_clock;
    e->name_len = (uint16_t)len;
    memcpy(e->name, name, len + 1);
    e->valid = true;
    e->next = dcache_buckets[b];
    dcache_buckets[b] = victim;
    spin_unlock(&dcache_lock);
}

static void dcache_invalidate(struct vnode *dir, const char *name)
{
    size_t len = str_len(name);
    if (len == 0 || len >= DCACHE_NAME_MAX) {
        return;
    }
    spin_lock(&dcache_lock);
    dcache_init_locked();
    uint32_t b = dcache_hash(dir, name, len);
    int32_t *pp = &dcache_buckets[b];
    while (*pp >= 0) {
        int32_t idx = *pp;
        struct dcache_entry *e = &dcache_pool[idx];
        if (e->valid && e->dir == dir && e->name_len == len && strcmp(e->name, name) == 0) {
            *pp = e->next;
            dcache_push_free_locked(idx);
            dcache_entries--;
            dcache_invalidations++;
            break;
        }
        pp = &e->next;
    }
    spin_unlock(&dcache_lock);
}

static void dcache_invalidate_vnode(const struct vnode *vn)
{
    if (!vn) {
        return;
    }
    spin_lock(&dcache_lock);
    dcache_init_locked();
    for (uint32_t b = 0; b < DCACHE_BUCKETS; b++) {
        int32_t *pp = &dcache_buckets[b];
        while (*pp >= 0) {
            int32_t idx = *pp;
            struct dcache_entry *e = &dcache_pool[idx];
            if (e->valid && (e->dir == vn || e->vn == vn)) {
                *pp = e->next;
                dcache_push_free_locked(idx);
                dcache_entries--;
                dcache_invalidations++;
            } else {
                pp = &e->next;
            }
        }
    }
    spin_unlock(&dcache_lock);
}

static void dcache_invalidate_fs(uint32_t dev, uint32_t fsid)
{
    spin_lock(&dcache_lock);
    dcache_init_locked();
    for (uint32_t b = 0; b < DCACHE_BUCKETS; b++) {
        int32_t *pp = &dcache_buckets[b];
        while (*pp >= 0) {
            int32_t idx = *pp;
            struct dcache_entry *e = &dcache_pool[idx];
            if (e->valid && e->dev == dev && e->fsid == fsid) {
                *pp = e->next;
                dcache_push_free_locked(idx);
                dcache_entries--;
                dcache_invalidations++;
            } else {
                pp = &e->next;
            }
        }
    }
    spin_unlock(&dcache_lock);
}

void vfs_dcache_stats(uint64_t *hits, uint64_t *misses, uint64_t *entries, uint64_t *invalidations)
{
    spin_lock(&dcache_lock);
    if (hits) *hits = dcache_hits;
    if (misses) *misses = dcache_misses;
    if (entries) *entries = dcache_entries;
    if (invalidations) *invalidations = dcache_invalidations;
    spin_unlock(&dcache_lock);
}

static size_t str_len(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

// ===== Page cache for mapped files =====

struct page_cache {
    struct vnode *vn;
    struct page_cache *next; // All caches, for reclaiming
    uint8_t **pages;
    uint8_t *dirty; // May have been modified through a shared mapping
    size_t slots;
    size_t used;
    uint64_t last_used; // Monotonic touch counter for LRU eviction
    // Set when a page is handed out for a mapping, cleared when a scan for mapped pages found
    // none: a large file that is only read then costs that scan once, not on every reclaim.
    bool maybe_mapped;
};

static struct page_cache *caches = NULL;
static size_t cached_pages = 0;
static uint64_t cache_clock = 0;

static uint8_t *cache_lookup(const struct vnode *vn, size_t index)
{
    if (!vn->cache || index >= vn->cache->slots || !vn->cache->pages[index]) {
        return NULL;
    }
    spin_lock(&page_cache_lock);
    vn->cache->last_used = ++cache_clock;
    spin_unlock(&page_cache_lock);
    return vn->cache->pages[index];
}

static void cache_remove_locked(struct page_cache *c, size_t index)
{
    free_page((paddr_t)(uintptr_t)c->pages[index]);
    c->pages[index] = NULL;
    c->dirty[index] = 0;
    c->used--;
    spin_lock(&page_cache_lock);
    cached_pages--;
    spin_unlock(&page_cache_lock);
}

// Drop the pages from `index` on; existing mappings keep theirs. Caller holds vn->lock (or refcount==0).
static void cache_drop_from(struct vnode *vn, size_t index)
{
    struct page_cache *c = vn->cache;
    if (!c) {
        return;
    }
    for (size_t i = index; i < c->slots; i++) {
        if (c->pages[i]) {
            cache_remove_locked(c, i);
        }
    }
    if (c->used == 0) {
        spin_lock(&page_cache_lock);
        struct page_cache **pp = &caches;
        while (*pp && *pp != c) {
            pp = &(*pp)->next;
        }
        if (*pp == c) {
            *pp = c->next;
        }
        spin_unlock(&page_cache_lock);
        kfree(c->pages);
        kfree(c->dirty);
        kfree(c);
        vn->cache = NULL;
    }
}

// Page `i`'s references, 0 if it is not cached. The scans of every file's cache hold only
// page_cache_lock, while the file's lock holder may remove the page meanwhile: read the slot
// once, and do not trust it to be allocated still. Removal looks again under the file's lock.
static uint32_t cached_refs(const struct page_cache *c, size_t i)
{
    uint8_t *page = __atomic_load_n(&c->pages[i], __ATOMIC_ACQUIRE);
    return page && !c->dirty[i] ? page_refs_racy((paddr_t)(uintptr_t)page) : 0;
}

static bool reclaimable(const struct page_cache *c, size_t i)
{
    return cached_refs(c, i) == 1;
}

// Clean, but mapped somewhere: freeable once mm_unmap_file_pages() has taken the mappings down.
static bool unmappable(const struct page_cache *c, size_t i)
{
    return cached_refs(c, i) > 1;
}

bool vfs_cache_page_clean_locked(const struct vnode *vn, size_t index, paddr_t pa)
{
    const struct page_cache *c = vn->cache;
    return c && index < c->slots && c->pages[index] && (paddr_t)(uintptr_t)c->pages[index] == pa &&
           !c->dirty[index];
}

static bool vnode_try_get(struct vnode *vn)
{
    int cur = __atomic_load_n(&vn->refcount, __ATOMIC_RELAXED);
    while (cur > 0) {
        if (__atomic_compare_exchange_n(&vn->refcount, &cur, cur + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return true;
        }
    }
    return false;
}

// Least recently used file, other than those in `skip`, with a page that `want` accepts; it is
// returned referenced.
static struct vnode *reclaim_candidate(bool (*want)(const struct page_cache *, size_t), const struct vnode *self,
                                       const struct vnode *const *skip, int nskip)
{
    for (;;) {
        struct vnode *cand = NULL;
        uint64_t best_lru = 0xffffffffffffffffULL;
        spin_lock(&page_cache_lock);
        for (struct page_cache *c = caches; c; c = c->next) {
            if (!c->vn || c->vn == self || c->used == 0 || c->last_used >= best_lru ||
                __atomic_load_n(&c->vn->refcount, __ATOMIC_RELAXED) <= 0) {
                continue;
            }
            bool skipped = false;
            for (int k = 0; k < nskip && !skipped; k++) {
                skipped = skip[k] == c->vn;
            }
            bool mapped_only = want == unmappable;
            if (mapped_only && !__atomic_load_n(&c->maybe_mapped, __ATOMIC_RELAXED)) {
                continue;
            }
            // Stop at the last cached page: a large file may have few of its slots filled.
            bool has = false;
            size_t seen = 0;
            for (size_t i = 0; !skipped && i < c->slots && !has && seen < __atomic_load_n(&c->used, __ATOMIC_RELAXED); i++) {
                if (__atomic_load_n(&c->pages[i], __ATOMIC_RELAXED)) {
                    seen++;
                    has = want(c, i);
                }
            }
            if (mapped_only && !skipped && !has) {
                __atomic_store_n(&c->maybe_mapped, false, __ATOMIC_RELAXED);
            }
            if (has) {
                best_lru = c->last_used;
                cand = c->vn;
            }
        }
        if (!cand) {
            spin_unlock(&page_cache_lock);
            return NULL;
        }
        if (vnode_try_get(cand)) {
            spin_unlock(&page_cache_lock);
            return cand;
        }
        // cand dropped to zero concurrently; retry the scan.
        spin_unlock(&page_cache_lock);
    }
}

// Pages a file being read keeps around where it reads: reclaiming its own cache, the caller
// that holds its lock (cache_load()) leaves this many pages either side of the one it loads.
#define RECLAIM_SELF_WINDOW 64
#define RECLAIM_ANYWHERE    ((size_t)-1)
#define RECLAIM_SKIP        16

// Free up to `target` of `vn`'s clean unmapped pages (its lock held), outside
// [avoid - window, avoid + window) unless `avoid` is RECLAIM_ANYWHERE. Mapped pages stay: freeing them
// needs their mappings taken down first.
static size_t reclaim_from_locked(struct vnode *vn, size_t target, size_t avoid)
{
    struct page_cache *c = vn->cache;
    size_t freed = 0, left = c ? c->used : 0; // Cached pages not yet looked at
    for (size_t i = 0; c && i < c->slots && freed < target && left > 0; i++) {
        if (!c->pages[i]) {
            continue;
        }
        left--;
        bool near = avoid != RECLAIM_ANYWHERE && i + RECLAIM_SELF_WINDOW > avoid && i < avoid + RECLAIM_SELF_WINDOW;
        if (!near && reclaimable(c, i)) {
            cache_remove_locked(c, i);
            freed++;
        }
    }
    return freed;
}

// Reclaim up to `target` clean unmapped pages, least recently used files first; returns how
// many. A file whose lock is busy (a reader holds it for each read) is waited for briefly, then
// skipped for the next: one busy file no longer stops reclaim. Other files' locks are only
// tried, so that no caller's lock is held while waiting for another's. Last, `self` (whose lock
// the caller holds) gives up pages away from `self_index`.
static size_t shrink_reclaim(size_t target, struct vnode *self, size_t self_index, bool anon_first)
{
    const struct vnode *skip[RECLAIM_SKIP];
    int nskip = 0;
    size_t total = 0;
    while (total < target) {
        struct vnode *cand = reclaim_candidate(reclaimable, self, skip, nskip);
        if (!cand) {
            break;
        }
        bool locked = vfs_mutex_trylock(&cand->lock);
        size_t freed = 0;
        if (!locked) {
            // Busy (a reader holds it for each read): its holder frees the pages when it
            // unlocks. Wait a little for that, unless a spinlock is held here.
            size_t before = pmm_free_pages();
            uint32_t want = (uint32_t)(target - total < 4096 ? target - total : 4096);
            __atomic_store_n(&cand->lock.reclaim_want, want, __ATOMIC_RELEASE);
            for (int tries = 0; tries < 64 && smp_cpu()->noff == 0 &&
                                __atomic_load_n(&cand->lock.reclaim_want, __ATOMIC_ACQUIRE) != 0;
                 tries++) {
                proc_yield();
            }
            size_t after = pmm_free_pages();
            freed = after > before ? after - before : 0;
            freed = freed > want ? want : freed;
        } else {
            freed = reclaim_from_locked(cand, target - total, RECLAIM_ANYWHERE);
            if (cand->cache && cand->cache->used == 0) {
                cache_drop_from(cand, 0);
            }
            vfs_mutex_unlock(&cand->lock);
        }
        if (freed == 0) {
            if (nskip == RECLAIM_SKIP) {
                vnode_put(cand);
                break;
            }
            skip[nskip++] = cand; // Compared only, never used
        }
        vnode_put(cand);
        total += freed;
    }
    if (total < target && self) {
        total += reclaim_from_locked(self, target - total, self_index); // Its cache stays
    }

    // A file page being loaded can take a cold anonymous page's place before the pages programs
    // run from do: taking those down under memory pressure only has every program fault its code
    // back in, and the system stops answering. Compressed only, since writing to the swap file
    // would take its lock under this one.
    if (anon_first && total < target && smp_cpu()->noff == 0) {
        total += mm_compress_anon(target - total);
    }

    // Then clean pages that are mapped: their mappings go first, and they are faulted in again
    // when used. That needs a TLB shootdown, so not while this hart holds a spinlock. Files whose
    // lock is busy are passed over.
    nskip = 0;
    while (total < target && smp_cpu()->noff == 0 && nskip < RECLAIM_SKIP) {
        struct vnode *cand = reclaim_candidate(unmappable, self, skip, nskip);
        if (!cand) {
            break;
        }
        size_t freed = 0;
        if (vfs_mutex_trylock(&cand->lock)) {
            mm_unmap_file_pages(cand, target - total);
            freed = reclaim_from_locked(cand, target - total, RECLAIM_ANYWHERE);
            if (cand->cache && cand->cache->used == 0) {
                cache_drop_from(cand, 0);
            }
            vfs_mutex_unlock(&cand->lock);
        }
        if (freed == 0) {
            skip[nskip++] = cand; // Compared only, never used
        }
        vnode_put(cand);
        total += freed;
    }
    if (total < target && self && smp_cpu()->noff == 0) {
        mm_unmap_file_pages(self, target - total);
        total += reclaim_from_locked(self, target - total, self_index);
    }
    return total;
}

static int cache_load(struct vnode *vn, size_t index, uint8_t **out)
{
    uint8_t *page = cache_lookup(vn, index);
    if (page) {
        *out = page;
        return 0;
    }
    while (pmm_free_pages() < 2048 && shrink_reclaim(256, vn, index, true) > 0) {
    }
    if (pmm_free_pages() < 1024) {
        return -ENOMEM;
    }
    page = (uint8_t *)(uintptr_t)alloc_pages_try(1);
    if (!page) {
        return -ENOMEM;
    }
    if (vn->ops->read(vn, index * PAGE_SIZE, page, PAGE_SIZE, 0) < 0) {
        free_page((paddr_t)(uintptr_t)page);
        return -EIO;
    }
    struct page_cache *c = vn->cache;
    if (!c) {
        c = (struct page_cache *)kzalloc(sizeof(*c));
        c->vn = vn;
        spin_lock(&page_cache_lock);
        c->next = caches;
        caches = c;
        c->last_used = ++cache_clock;
        spin_unlock(&page_cache_lock);
        vn->cache = c;
    }
    if (index >= c->slots) {
        size_t slots = align_up(vn->size, PAGE_SIZE) / PAGE_SIZE;
        slots = slots > index ? slots : index + 1;
        uint8_t **pages = (uint8_t **)kzalloc(slots * sizeof(*pages));
        uint8_t *dirty = (uint8_t *)kzalloc(slots);
        if (c->slots) {
            memcpy(pages, c->pages, c->slots * sizeof(*pages));
            memcpy(dirty, c->dirty, c->slots);
        }
        uint8_t **old_pages = c->pages;
        uint8_t *old_dirty = c->dirty;
        spin_lock(&page_cache_lock); // shrink_reclaim() scans the arrays under it
        c->pages = pages;
        c->dirty = dirty;
        c->slots = slots;
        spin_unlock(&page_cache_lock);
        kfree(old_pages);
        kfree(old_dirty);
    }
    c->pages[index] = page;
    c->used++;
    spin_lock(&page_cache_lock);
    c->last_used = ++cache_clock;
    cached_pages++;
    spin_unlock(&page_cache_lock);
    *out = page;
    return 0;
}

// Pages `index`..`index + count` of `vn`, each referenced, 0 where there is none. The caller
// faults in one of them and reads the rest if they are there (fault-around), so a page that could
// not be allocated has to be reported whichever page it is: out of memory is not "no such page",
// and the caller must reclaim rather than send SIGBUS.
int vfs_get_pages(struct vnode *vn, size_t index, size_t count, paddr_t *out)
{
    int first_err = 0;
    bool no_memory = false;
    vfs_mutex_lock(&vn->lock);
    for (size_t i = 0; i < count; i++) {
        int err = -ENXIO;
        out[i] = 0;
        // Devices that can be mapped have no size; their get_page() knows the bounds.
        if (vn->type == VNODE_CHARDEV || (index + i) * PAGE_SIZE < vn->size) {
            if (vn->ops->get_page) {
                err = vn->ops->get_page(vn, index + i, &out[i]);
            } else {
                uint8_t *page = NULL;
                err = cache_load(vn, index + i, &page);
                if (err == 0) {
                    out[i] = (paddr_t)(uintptr_t)page;
                    page_get(out[i]);
                    __atomic_store_n(&vn->cache->maybe_mapped, true, __ATOMIC_RELAXED);
                }
            }
        }
        first_err = i == 0 ? err : first_err;
        no_memory = no_memory || err == -ENOMEM;
    }
    vfs_mutex_unlock(&vn->lock);
    return no_memory ? -ENOMEM : first_err;
}

static void sync_vnode(struct vnode *vn);
static void touch(struct vnode *vn, bool modified);

// A write through a shared mapping: the page goes back to the file on sync, and, as for
// write(), the file counts as modified now.
void vfs_mark_page_dirty(struct vnode *vn, size_t index)
{
    vfs_mutex_lock(&vn->lock);
    if (cache_lookup(vn, index)) {
        vn->cache->dirty[index] = 1;
    }
    if (vn->type == VNODE_FILE) {
        touch(vn, true);
    }
    vfs_mutex_unlock(&vn->lock);
}

// A read through a mapping: the access time as for read()
void vfs_note_mapped_read(struct vnode *vn)
{
    if (vn->type != VNODE_FILE || vn->atime > vn->mtime) {
        return;
    }
    vfs_mutex_lock(&vn->lock);
    if (vn->atime <= vn->mtime) {
        vn->atime = realtime_ns();
        sync_vnode(vn);
    }
    vfs_mutex_unlock(&vn->lock);
}

// Write modified pages back to the file (caller holds vn->lock).
static void sync_pages_locked(struct vnode *vn)
{
    struct page_cache *c = vn->cache;
    bool wrote = false;
    bool is_disk = (vn->dev == DEV_DISK);
    if (is_disk) {
        vfs_disk_tx_begin();
    }
    for (size_t i = 0; c && i < c->slots && i * PAGE_SIZE < vn->size; i++) {
        if (!c->dirty[i]) {
            continue;
        }
        size_t left = vn->size - i * PAGE_SIZE;
        vn->ops->write(vn, i * PAGE_SIZE, c->pages[i], left < PAGE_SIZE ? left : PAGE_SIZE, 0);
        // A page that is still mapped can be modified again without another fault.
        c->dirty[i] = page_refs((paddr_t)(uintptr_t)c->pages[i]) > 1;
        wrote = true;
    }
    if (wrote) {
        vn->mtime = vn->ctime = realtime_ns();
        if (vn->ops->sync) {
            vn->ops->sync(vn);
        }
    }
    if (is_disk) {
        vfs_disk_tx_end();
    }
}

void vfs_sync_pages(struct vnode *vn)
{
    vfs_mutex_lock(&vn->lock);
    sync_pages_locked(vn);
    vfs_mutex_unlock(&vn->lock);
}

int vfs_fsync(struct vnode *vn)
{
    if (vn && (vn->type == VNODE_PIPE || vn->type == VNODE_SOCKET || vn->type == VNODE_EVENT)) {
        return -EINVAL; // Nothing to write back, as on Linux
    }
    if (vn) {
        vfs_mutex_lock(&vn->lock);
        sync_pages_locked(vn);
        vfs_mutex_unlock(&vn->lock);
    }
    return vfs_disk_commit();
}

void vfs_sync_all(void)
{
    vfs_disk_sync_all();
}

size_t vfs_shrink_page_cache(size_t target)
{
    return shrink_reclaim(target, NULL, RECLAIM_ANYWHERE, false);
}

size_t vfs_page_cache_reclaimable(void)
{
    size_t n = 0;
    spin_lock(&page_cache_lock);
    for (struct page_cache *c = caches; c; c = c->next) {
        // A large file may have few pages cached: stop at the last one rather than walk every slot,
        // since this runs under page_cache_lock and the other harts' faults wait for it. The count
        // changes under the file's lock, so like the references it is only an estimate here.
        size_t seen = 0;
        for (size_t i = 0; i < c->slots && seen < __atomic_load_n(&c->used, __ATOMIC_RELAXED); i++) {
            if (__atomic_load_n(&c->pages[i], __ATOMIC_RELAXED)) {
                seen++;
                n += (reclaimable(c, i) || unmappable(c, i));
            }
        }
    }
    spin_unlock(&page_cache_lock);
    return n;
}

size_t vfs_page_cache_size(void)
{
    return cached_pages;
}

// Copy between a buffer and the cached pages of a file range. Pages that are not cached are
// skipped, because the file system itself has their contents.
static void cache_overlay(struct vnode *vn, size_t offset, uint8_t *buf, size_t len, bool to_cache)
{
    for (size_t done = 0; vn->cache && done < len;) {
        size_t off = (offset + done) % PAGE_SIZE;
        size_t n = PAGE_SIZE - off < len - done ? PAGE_SIZE - off : len - done;
        uint8_t *page = cache_lookup(vn, (offset + done) / PAGE_SIZE);
        if (page && to_cache) {
            memcpy(page + off, buf + done, n);
        } else if (page) {
            memcpy(buf + done, page + off, n);
        }
        done += n;
    }
}

static int truncate_file(struct vnode *vn, size_t new_size)
{
    int err = vn->ops->truncate(vn, new_size);
    if (err == 0 && vn->cache) {
        uint8_t *tail = new_size % PAGE_SIZE ? cache_lookup(vn, new_size / PAGE_SIZE) : NULL;
        if (tail) {
            memset(tail + new_size % PAGE_SIZE, 0, PAGE_SIZE - new_size % PAGE_SIZE);
        }
        cache_drop_from(vn, align_up(new_size, PAGE_SIZE) / PAGE_SIZE);
    }
    return err;
}

// ===== Vnodes =====

void vnode_init(struct vnode *vn, uint32_t mode)
{
    vfs_mutex_init(&vn->lock);
    switch (mode & S_IFMT) {
    case S_IFDIR:
        vn->type = VNODE_DIR;
        break;
    case S_IFLNK:
        vn->type = VNODE_SYMLINK;
        break;
    case S_IFCHR:
    case S_IFBLK: // Device nodes; vfs_openat() finds the driver by number
        vn->type = VNODE_CHARDEV;
        break;
    case S_IFIFO:
        vn->type = VNODE_PIPE;
        break;
    case S_IFSOCK:
        vn->type = VNODE_SOCKET;
        break;
    default:
        vn->type = VNODE_FILE;
        break;
    }
    vn->mode = mode;
    vn->refcount = 1;
    vn->atime = vn->mtime = vn->ctime = realtime_ns();
}

struct vnode *vnode_get(struct vnode *vn)
{
    __atomic_fetch_add(&vn->refcount, 1, __ATOMIC_RELAXED);
    return vn;
}

static bool drop_ref(struct vnode *vn)
{
    return __atomic_sub_fetch(&vn->refcount, 1, __ATOMIC_ACQ_REL) == 0 && vn->ops && vn->ops->release;
}

void vnode_put_locked(struct vnode *vn)
{
    if (drop_ref(vn)) {
        cache_drop_from(vn, 0);
        inotify_vnode_gone(vn);
        kfree(vn->path);
        vn->path = NULL;
        vn->ops->release(vn);
    }
}

void vnode_put(struct vnode *vn)
{
    if (vn && drop_ref(vn)) {
        // Only unlinked vnodes get here, so nobody can look this one up again.
        dcache_invalidate_vnode(vn);
        cache_drop_from(vn, 0);
        inotify_vnode_gone(vn);
        kfree(vn->path);
        vn->path = NULL;
        vn->ops->release(vn);
    }
}

static void sync_vnode(struct vnode *vn)
{
    if (vn->ops->sync) {
        vn->ops->sync(vn);
    }
}

static void touch(struct vnode *vn, bool modified)
{
    vn->ctime = realtime_ns();
    if (modified) {
        vn->mtime = vn->ctime;
    }
    sync_vnode(vn);
}

// ===== Permissions =====

static bool in_group(const struct proc_group *g, uint32_t gid, bool effective)
{
    if (gid == (effective ? g->egid : g->gid)) {
        return true;
    }
    for (int i = 0; i < g->ngroups; i++) {
        if (g->groups[i] == gid) {
            return true;
        }
    }
    return false;
}

static int check_access_as(const struct vnode *vn, int mask, bool effective)
{
    const struct proc_group *g = proc_current()->group;
    if (!g) {
        return 0; // Kernel boot code
    }
    uint32_t uid = effective ? g->euid : g->uid;
    if (uid == 0) {
        // The superuser may do anything except execute files nobody may execute.
        return (mask & X_OK) && vn->type != VNODE_DIR && !(vn->mode & 0111) ? -EACCES : 0;
    }
    uint32_t bits = uid == vn->uid ? vn->mode >> 6 : in_group(g, vn->gid, effective) ? vn->mode >> 3 : vn->mode;
    return ((uint32_t)mask & ~bits & 7) ? -EACCES : 0;
}

static int check_access(const struct vnode *vn, int mask)
{
    return check_access_as(vn, mask, true);
}

static bool is_owner(const struct vnode *vn)
{
    const struct proc_group *g = proc_current()->group;
    return !g || g->euid == 0 || g->euid == vn->uid;
}

static int may_delete(const struct vnode *dir, const struct vnode *vn)
{
    int err = check_access(dir, W_OK | X_OK);
    if (err == 0 && (dir->mode & S_ISVTX) && !is_owner(dir) && !is_owner(vn)) {
        err = -EPERM;
    }
    return err;
}

// ===== Path walking =====

struct walk {
    struct vnode *dir;  // Directory holding the last component
    struct vnode *vn;   // Result, or NULL if the last component does not exist
    bool must_be_dir;   // The path ended in a slash
    bool special;       // The last component is "/", ".", or ".."
    char last[VFS_NAME_MAX + 1];
};

// The root directory of the calling process: the real root, or the one chroot() set
static struct vnode *process_root(void)
{
    struct process *p = proc_current();
    struct proc_group *g = p ? p->group : NULL;
    return g && g->root ? g->root : root_vnode;
}

static struct vnode *start_dir(struct vnode *at, const char *path)
{
    if (path[0] == '/') {
        return process_root();
    }
    if (at) {
        return at;
    }
    struct proc_group *g = proc_current()->group;
    return g && g->cwd ? g->cwd : root_vnode;
}

static struct vnode *walk_component(struct vnode *dir, const char *name)
{
    if (strcmp(name, ".") == 0) {
        return dir;
    }
    if (strcmp(name, "..") == 0) {
        return dir == process_root() ? dir : dir->parent;
    }
    bool cacheable = (dir->dev == DEV_DISK || dir->dev == DEV_TMPFS);
    size_t len = cacheable ? str_len(name) : 0;
    struct vnode *vn = cacheable ? dcache_lookup(dir, name, len) : NULL;
    if (!vn) {
        vfs_mutex_lock(&dir->lock);
        vn = dir->ops->lookup(dir, name);
        if (vn && vn->type == VNODE_DIR) {
            vn->parent = dir;
        }
        vfs_mutex_unlock(&dir->lock);
        if (vn && cacheable) {
            dcache_insert(dir, name, len, vn);
        }
    }
    if (vn && vn->type == VNODE_DIR) {
        while (vn->mounted) {
            vn = vn->mounted;
        }
    }
    return vn;
}

// Replace the consumed part of `buf` with the symlink's target, keeping the unparsed `rest`.
static int expand_symlink(struct vnode *link, char *buf, const char *rest)
{
    char *joined = (char *)kmalloc(VFS_PATH_MAX);
    if (!joined) {
        return -ENOMEM;
    }
    ssize_t n = link->ops->read(link, 0, joined, VFS_PATH_MAX, 0);
    size_t rest_len = str_len(rest);
    int err = n < 0 ? (int)n : n == 0 ? -ENOENT : (size_t)n + rest_len + 1 > VFS_PATH_MAX ? -ENAMETOOLONG : 0;
    if (err == 0) {
        memcpy(joined + n, rest, rest_len + 1);
        memcpy(buf, joined, (size_t)n + rest_len + 1);
    }
    kfree(joined);
    return err;
}

static int walk_buffer(struct vnode *cur, struct vnode *cap_root, const char *path, bool follow, struct walk *w)
{
    char *buf = NULL; // Allocated lazily only when expanding a symlink
    const char *p = path;
    int depth = 0;
    int ret = 0;
    for (;;) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') { // Only slashes were left: "/", or a symlink to it
            w->dir = cur;
            w->vn = cur;
            w->special = true;
            ret = 0;
            break;
        }
        const char *start = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len > VFS_NAME_MAX) {
            ret = -ENAMETOOLONG;
            break;
        }
        memcpy(w->last, start, len);
        w->last[len] = '\0';
        const char *rest = p;
        while (*p == '/') {
            p++;
        }
        bool is_last = *p == '\0';
        bool slash = p != rest;

        if (cur->type != VNODE_DIR) {
            ret = -ENOTDIR;
            break;
        }
        int err = check_access(cur, X_OK);
        if (err != 0) {
            ret = err;
            break;
        }
        if (cap_root && strcmp(w->last, "..") == 0 && cur == cap_root) {
            ret = -ENOTCAPABLE;
            break;
        }
        struct vnode *next = walk_component(cur, w->last);
        bool special = w->last[0] == '.' && (len == 1 || (len == 2 && w->last[1] == '.'));
        if (!next) {
            if (!is_last || special) {
                ret = -ENOENT;
                break;
            }
            w->dir = cur;
            w->vn = NULL;
            w->must_be_dir = slash;
            w->special = false;
            ret = 0;
            break;
        }
        if (next->type == VNODE_SYMLINK && (!is_last || slash || follow)) {
            if (++depth > VFS_SYMLINK_MAX_DEPTH) {
                ret = -ELOOP;
                break;
            }
            if (!buf) {
                buf = (char *)kmalloc(VFS_PATH_MAX);
                if (!buf) {
                    ret = -ENOMEM;
                    break;
                }
            }
            err = expand_symlink(next, buf, rest);
            if (err != 0) {
                ret = err;
                break;
            }
            p = buf;
            if (*p == '/') {
                if (cap_root) {
                    ret = -ECAPMODE;
                    break;
                }
                cur = root_vnode;
            }
            continue;
        }
        if (is_last) {
            if (slash && next->type != VNODE_DIR) {
                ret = -ENOTDIR;
                break;
            }
            w->dir = cur;
            w->vn = next;
            w->must_be_dir = slash;
            w->special = special;
            ret = 0;
            break;
        }
        cur = next;
    }
    if (buf) {
        kfree(buf);
    }
    return ret;
}

static int walk_path(struct vnode *at, const char *path, bool follow, struct walk *w)
{
    size_t len = str_len(path);
    if (len == 0) {
        return -ENOENT;
    }
    if (len >= VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    struct process *cur_p = proc_current();
    bool cap_mode = cur_p && cur_p->group && cur_p->group->cap_mode;
    if (cap_mode && (path[0] == '/' || !at)) {
        return -ECAPMODE;
    }
    return walk_buffer(start_dir(at, path), cap_mode ? at : NULL, path, follow, w);
}

// ===== Creating and removing names =====

static bool is_mount_point(struct vnode *dir, const char *name)
{
    struct vnode *vn = dir->ops->lookup(dir, name);
    return vn && vn->mounted;
}

// Create an inode named by `w`. The new vnode is borrowed from the directory.
static int create_node(struct walk *w, uint32_t mode, const char *target, struct vnode **out)
{
    struct vnode *dir = w->dir;
    if (w->vn) {
        return -EEXIST;
    }
    if (w->must_be_dir && (mode & S_IFMT) != S_IFDIR) {
        return -ENOENT;
    }
    int err = check_access(dir, W_OK | X_OK);
    if (err != 0) {
        return err;
    }
    if (dir->nlink == 0) {
        return -ENOENT; // The directory has been removed
    }
    if (!dir->ops->alloc) {
        return -EACCES;
    }
    if ((mode & S_IFMT) == S_IFDIR && dir->nlink >= NLINK_MAX) {
        return -EMLINK;
    }
    const struct proc_group *g = proc_current()->group;
    if (g && (mode & S_IFMT) != S_IFLNK) {
        mode &= ~g->umask;
    }
    struct vnode *vn = dir->ops->alloc(dir, mode);
    if (!vn) {
        return -ENOSPC;
    }
    vn->uid = g ? g->euid : 0;
    vn->gid = (dir->mode & S_ISGID) ? dir->gid : g ? g->egid : 0;
    if ((dir->mode & S_ISGID) && vn->type == VNODE_DIR) {
        vn->mode |= S_ISGID;
    }
    if (target) {
        size_t len = str_len(target);
        ssize_t n = vn->ops->write(vn, 0, target, len, 0);
        err = n == (ssize_t)len ? 0 : n < 0 ? (int)n : -ENOSPC;
    }
    if (err == 0) {
        err = dir->ops->add(dir, w->last, vn);
    }
    if (err != 0) {
        vnode_put_locked(vn);
        return err;
    }
    vn->nlink = 1;
    if (vn->type == VNODE_DIR) {
        vn->nlink = 2;
        vn->parent = dir;
        dir->nlink++;
    }
    sync_vnode(vn);
    touch(dir, true);
    if (dir->dev == DEV_DISK || dir->dev == DEV_TMPFS) {
        dcache_insert(dir, w->last, str_len(w->last), vn);
    }
    inotify_event(dir, IN_CREATE | (vn->type == VNODE_DIR ? IN_ISDIR : 0), 0, w->last);
    if (out) {
        *out = vn;
    }
    return 0;
}

// A directory entry for `vn` in `dir` is gone; drop the link.
static void drop_link(struct vnode *dir, struct vnode *vn)
{
    if (vn->type == VNODE_DIR) {
        dir->nlink--;
        vn->nlink = 0;
        vn->parent = NULL;
    } else {
        vn->nlink--;
    }
    touch(vn, false);
    if (vn->nlink == 0) {
        vnode_put_locked(vn);
    } else {
        inotify_event(vn, IN_ATTRIB, 0, NULL); // The link count changed
    }
}

static int link_locked(struct vnode *old_at, const char *old_path, struct vnode *new_at,
                       const char *new_path, bool follow)
{
    struct walk w;
    int err = walk_path(old_at, old_path, follow, &w);
    if (err != 0) {
        return err;
    }
    struct vnode *vn = w.vn;
    if (!vn) {
        return -ENOENT;
    }
    if (vn->type == VNODE_DIR) {
        return -EPERM;
    }
    err = walk_path(new_at, new_path, false, &w);
    if (err != 0) {
        return err;
    }
    if (w.vn) {
        return -EEXIST;
    }
    if (w.must_be_dir) {
        return -ENOENT;
    }
    if (w.dir->dev != vn->dev || w.dir->fsid != vn->fsid || !w.dir->ops->add) {
        return -EXDEV;
    }
    if (vn->nlink >= NLINK_MAX) {
        return -EMLINK;
    }
    err = check_access(w.dir, W_OK | X_OK);
    if (err == 0) {
        bool is_disk = (w.dir->dev == DEV_DISK);
        if (is_disk) {
            vfs_disk_tx_begin();
        }
        err = w.dir->ops->add(w.dir, w.last, vn);
        if (err == 0) {
            vn->nlink++;
            touch(vn, false);
            touch(w.dir, true);
            if (w.dir->dev == DEV_DISK || w.dir->dev == DEV_TMPFS) {
                dcache_insert(w.dir, w.last, str_len(w.last), vn);
            }
            inotify_event(w.dir, IN_CREATE, 0, w.last);
            inotify_event(vn, IN_ATTRIB, 0, NULL);
        }
        if (is_disk) {
            vfs_disk_tx_end();
        }
    }
    return err;
}

static int unlink_locked(struct vnode *at, const char *path, bool is_dir)
{
    struct walk w;
    int err = walk_path(at, path, false, &w);
    if (err != 0) {
        return err;
    }
    if (!w.vn) {
        return -ENOENT;
    }
    if (w.special) {
        return !is_dir ? -EISDIR : w.vn == root_vnode ? -EBUSY : strcmp(w.last, "..") == 0 ? -ENOTEMPTY : -EINVAL;
    }
    if (is_dir != (w.vn->type == VNODE_DIR)) {
        return is_dir ? -ENOTDIR : -EISDIR;
    }
    err = may_delete(w.dir, w.vn);
    if (err != 0) {
        return err;
    }
    if (!w.dir->ops->remove || is_mount_point(w.dir, w.last)) {
        return -EBUSY;
    }
    if (is_dir && (!w.vn->ops->is_empty || !w.vn->ops->is_empty(w.vn))) {
        return -ENOTEMPTY;
    }
    bool is_disk = (w.dir->dev == DEV_DISK);
    if (is_disk) {
        vfs_disk_tx_begin();
    }
    err = w.dir->ops->remove(w.dir, w.last);
    if (err == 0) {
        dcache_invalidate(w.dir, w.last);
        if (is_dir) {
            dcache_invalidate_vnode(w.vn);
        }
        inotify_event(w.dir, IN_DELETE | (is_dir ? IN_ISDIR : 0), 0, w.last);
        drop_link(w.dir, w.vn);
        touch(w.dir, true);
    }
    if (is_disk) {
        vfs_disk_tx_end();
    }
    return err;
}

static int rename_locked(struct walk *from, struct walk *to, bool no_replace)
{
    struct vnode *src = from->vn;
    struct vnode *dst = to->vn;
    if (!src) {
        return -ENOENT;
    }
    if (from->special || to->special) {
        return -EBUSY;
    }
    bool src_dir = src->type == VNODE_DIR;
    if ((to->must_be_dir || from->must_be_dir) && !src_dir) {
        return -ENOTDIR;
    }
    if (dst && no_replace) {
        return -EEXIST;
    }
    if (from->dir->dev != to->dir->dev || from->dir->fsid != to->dir->fsid || !from->dir->ops->remove) {
        return -EXDEV;
    }
    if (is_mount_point(from->dir, from->last) || (dst && is_mount_point(to->dir, to->last))) {
        return -EBUSY;
    }
    if (src == dst) {
        return 0; // Two links to the same file
    }
    for (struct vnode *d = to->dir; src_dir && d; d = d->parent == d ? NULL : d->parent) {
        if (d == src) {
            return -EINVAL; // A directory cannot move into itself
        }
    }
    int err = may_delete(from->dir, src);
    if (err == 0) {
        err = dst ? may_delete(to->dir, dst) : check_access(to->dir, W_OK | X_OK);
    }
    if (err == 0 && src_dir && from->dir != to->dir) {
        err = check_access(src, W_OK); // Its ".." changes
    }
    if (err != 0) {
        return err;
    }
    if (dst) {
        if (src_dir != (dst->type == VNODE_DIR)) {
            return src_dir ? -ENOTDIR : -EISDIR;
        }
        if (src_dir && !dst->ops->is_empty(dst)) {
            return -ENOTEMPTY;
        }
        err = to->dir->ops->replace(to->dir, to->last, src);
    } else {
        err = to->dir->ops->add(to->dir, to->last, src);
    }
    if (err != 0) {
        return err;
    }
    err = from->dir->ops->remove(from->dir, from->last);
    if (err != 0) {
        if (dst) {
            (void)to->dir->ops->replace(to->dir, to->last, dst);
        } else if (to->dir->ops->remove) {
            (void)to->dir->ops->remove(to->dir, to->last);
        }
        return err;
    }
    dcache_invalidate(from->dir, from->last);
    dcache_invalidate(to->dir, to->last);
    if (dst) {
        dcache_invalidate_vnode(dst);
    }
    if (src_dir) {
        dcache_invalidate_vnode(src);
    }
    uint32_t cookie = inotify_cookie();
    uint32_t isdir = src_dir ? IN_ISDIR : 0;
    inotify_event(from->dir, IN_MOVED_FROM | isdir, cookie, from->last);
    inotify_event(to->dir, IN_MOVED_TO | isdir, cookie, to->last);
    inotify_event(src, IN_MOVE_SELF, 0, NULL);
    if (dst) {
        drop_link(to->dir, dst);
    }
    if (src_dir) {
        from->dir->nlink--;
        to->dir->nlink++;
        src->parent = to->dir;
    }
    touch(src, false);
    touch(from->dir, true);
    if (from->dir != to->dir) {
        touch(to->dir, true);
    }
    return 0;
}

int vfs_mkdirat(struct vnode *at, const char *path, uint32_t mode)
{
    ns_write_lock();
    struct walk w;
    int ret = walk_path(at, path, false, &w);
    if (ret == 0) {
        bool is_disk = (w.dir->dev == DEV_DISK);
        if (is_disk) {
            vfs_disk_tx_begin();
        }
        ret = create_node(&w, S_IFDIR | (mode & (0777 | S_ISVTX)), NULL, NULL);
        if (is_disk) {
            vfs_disk_tx_end();
        }
    }
    ns_write_unlock();
    return ret;
}

int vfs_mknodat(struct vnode *at, const char *path, uint32_t mode, uint64_t dev)
{
    uint32_t type = mode & S_IFMT;
    if (type == 0) {
        type = S_IFREG;
    }
    bool device = type == S_IFCHR || type == S_IFBLK;
    if (device && proc_current()->group->euid != 0) {
        return -EPERM;
    }
    if (type != S_IFREG && type != S_IFIFO && type != S_IFSOCK && !device) {
        return -EINVAL;
    }
    ns_write_lock();
    struct walk w;
    struct vnode *vn = NULL;
    int ret = walk_path(at, path, false, &w);
    if (ret == 0) {
        bool is_disk = (w.dir->dev == DEV_DISK);
        if (is_disk) {
            vfs_disk_tx_begin();
        }
        ret = create_node(&w, type | (mode & 07777), NULL, &vn);
        if (ret == 0 && device) {
            vn->rdev = dev;
            sync_vnode(vn);
        }
        if (is_disk) {
            vfs_disk_tx_end();
        }
    }
    ns_write_unlock();
    return ret;
}

int vfs_mksock(const char *path, struct vnode **out)
{
    struct walk w;
    struct vnode *vn = NULL;
    ns_write_lock();
    int ret = walk_path(NULL, path, false, &w);
    if (ret == 0) {
        bool is_disk = (w.dir->dev == DEV_DISK);
        if (is_disk) {
            vfs_disk_tx_begin();
        }
        ret = create_node(&w, S_IFSOCK | 0777, NULL, &vn);
        if (ret == 0) {
            *out = vnode_get(vn);
        }
        if (is_disk) {
            vfs_disk_tx_end();
        }
    }
    ns_write_unlock();
    return ret;
}

int vfs_symlinkat(const char *target, struct vnode *at, const char *path)
{
    if (target[0] == '\0') {
        return -ENOENT;
    }
    ns_write_lock();
    struct walk w;
    int ret = walk_path(at, path, false, &w);
    if (ret == 0) {
        bool is_disk = (w.dir->dev == DEV_DISK);
        if (is_disk) {
            vfs_disk_tx_begin();
        }
        ret = create_node(&w, S_IFLNK | 0777, target, NULL);
        if (is_disk) {
            vfs_disk_tx_end();
        }
    }
    ns_write_unlock();
    return ret;
}

int vfs_linkat(struct vnode *old_at, const char *old_path, struct vnode *new_at,
               const char *new_path, bool follow)
{
    ns_write_lock();
    int ret = link_locked(old_at, old_path, new_at, new_path, follow);
    ns_write_unlock();
    return ret;
}

int vfs_unlinkat(struct vnode *at, const char *path, bool is_dir)
{
    ns_write_lock();
    int ret = unlink_locked(at, path, is_dir);
    ns_write_unlock();
    return ret;
}

int vfs_renameat(struct vnode *old_at, const char *old_path, struct vnode *new_at,
                 const char *new_path, bool no_replace)
{
    struct walk from;
    struct walk to;
    ns_write_lock();
    int ret = walk_path(old_at, old_path, false, &from);
    if (ret == 0) {
        ret = walk_path(new_at, new_path, false, &to);
    }
    if (ret == 0) {
        bool is_disk = (from.dir->dev == DEV_DISK || to.dir->dev == DEV_DISK);
        if (is_disk) {
            vfs_disk_tx_begin();
        }
        ret = rename_locked(&from, &to, no_replace);
        if (is_disk) {
            vfs_disk_tx_end();
        }
    }
    ns_write_unlock();
    return ret;
}

// ===== Lookup, mounts, and the current directory =====

int vfs_lookupat(struct vnode *at, const char *path, bool follow, struct vnode **out)
{
    struct walk w;
    ns_read_lock();
    int ret = walk_path(at, path, follow, &w);
    if (ret == 0 && !w.vn) {
        ret = -ENOENT;
    }
    if (ret == 0) {
        *out = vnode_get(w.vn);
    }
    ns_read_unlock();
    return ret;
}

// The mount table, in mount order. Protected by fs_mutex.
struct mount {
    struct mount *next;
    struct vnode *root;    // Root of the mounted file system
    struct vnode *covered; // Referenced directory it is mounted on; NULL for /
    char source[64];
    char fstype[16];
    unsigned long flags;   // MS_* flags, which are recorded but only MS_RDONLY is shown
    bool permanent;        // /, /dev, and /proc stay
};

static struct mount *mounts;

#define MS_RDONLY  1UL
#define MS_NOSUID  2UL
#define MS_NODEV   4UL
#define MS_NOEXEC  8UL
#define MS_REMOUNT 32UL
#define MS_BIND    4096UL
#define MS_MOVE    8192UL
#define MS_SILENT  32768UL
#define MNT_FORCE  1
#define MNT_DETACH 2
#define UMOUNT_NOFOLLOW 8

static void copy_name(char *dst, size_t size, const char *src)
{
    size_t i = 0;
    for (; src && src[i] && i + 1 < size; i++) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

static void add_mount_locked(struct vnode *root, struct vnode *covered, const char *source, const char *fstype,
                             unsigned long flags, bool permanent)
{
    struct mount *m = (struct mount *)kzalloc(sizeof(struct mount));
    m->root = root;
    m->covered = covered;
    copy_name(m->source, sizeof(m->source), source);
    copy_name(m->fstype, sizeof(m->fstype), fstype);
    m->flags = flags;
    m->permanent = permanent;
    struct mount **tail = &mounts;
    while (*tail) {
        tail = &(*tail)->next;
    }
    *tail = m;
}

// Put `fs_root` on the directory `covered`, which the mount keeps referenced.
static int attach_locked(struct vnode *covered, struct vnode *fs_root)
{
    if (covered->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    if (covered == root_vnode || covered->mounted) {
        return -EBUSY;
    }
    covered->mounted = fs_root;
    fs_root->covers = covered;
    fs_root->parent = covered->parent;
    return 0;
}

int vfs_mount(const char *path, struct vnode *fs_root)
{
    static const char *const names[][3] = {
        {"/dev", "devfs", "devtmpfs"}, {"/tmp", "tmpfs", "tmpfs"}, {"/run", "tmpfs", "tmpfs"}, {"/proc", "proc", "proc"},
    };
    ns_write_lock();
    if (!path) {
        root_vnode = fs_root;
        fs_root->parent = fs_root;
        add_mount_locked(fs_root, NULL, "/dev/vda", "vfs", 0, true);
        ns_write_unlock();
        return 0;
    }
    ns_write_unlock();
    struct vnode *covered = NULL;
    int err = vfs_lookupat(NULL, path, true, &covered);
    if (err != 0) {
        return err;
    }
    ns_write_lock();
    err = attach_locked(covered, fs_root);
    if (err == 0) {
        dcache_invalidate_vnode(covered);
        const char *source = "none";
        const char *fstype = "unknown";
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (strcmp(path, names[i][0]) == 0) {
                source = names[i][1];
                fstype = names[i][2];
            }
        }
        add_mount_locked(fs_root, covered, source, fstype, 0, strcmp(path, "/tmp") != 0 && strcmp(path, "/run") != 0);
    }
    ns_write_unlock();
    if (err != 0) {
        vnode_put(covered);
    }
    return err;
}

static uint32_t parse_mode(const char *data, uint32_t fallback)
{
    for (const char *p = data; p && *p; p++) {
        if ((p == data || p[-1] == ',') && p[0] == 'm' && p[1] == 'o' && p[2] == 'd' && p[3] == 'e' &&
            p[4] == '=') {
            uint32_t mode = 0;
            for (p += 5; *p >= '0' && *p <= '7'; p++) {
                mode = mode * 8 + (uint32_t)(*p - '0');
            }
            return mode & 07777;
        }
    }
    return fallback;
}

static struct mount *mount_of_root_locked(struct vnode *root)
{
    for (struct mount *m = mounts; m; m = m->next) {
        if (m->root == root) {
            return m;
        }
    }
    return NULL;
}

// The root of the file system that holds the directory `d`
static struct vnode *fs_root_of(struct vnode *d)
{
    while (d != root_vnode && !d->covers && d->parent && d->parent != d) {
        d = d->parent;
    }
    return d;
}

int vfs_mount_fs(const char *source, const char *target, const char *fstype, unsigned long flags,
                 const char *data)
{
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    flags &= ~MS_SILENT;
    struct vnode *covered = NULL;
    int err = vfs_lookupat(NULL, target, true, &covered);
    if (err != 0) {
        return err;
    }
    if (flags & MS_REMOUNT) {
        ns_write_lock();
        struct mount *m = mount_of_root_locked(covered);
        if (m) {
            m->flags = flags & ~MS_REMOUNT;
        }
        ns_write_unlock();
        vnode_put(covered);
        return m ? 0 : -EINVAL;
    }
    if (flags & (MS_BIND | MS_MOVE)) {
        vnode_put(covered);
        return -EINVAL;
    }
    struct vnode *root = NULL;
    if (!fstype) {
        err = -EINVAL;
    } else if (strcmp(fstype, "tmpfs") == 0) {
        root = tmpfs_create_root(parse_mode(data, 01777));
    } else if (strcmp(fstype, "proc") == 0) {
        root = procfs_create_root();
    } else if (strcmp(fstype, "devtmpfs") == 0 || strcmp(fstype, "devfs") == 0) {
        root = devfs_create_root();
    } else {
        err = -ENODEV;
    }
    if (root) {
        ns_write_lock();
        err = attach_locked(covered, root);
        if (err == 0) {
            dcache_invalidate_vnode(covered);
            add_mount_locked(root, covered, source && source[0] ? source : "none", fstype, flags, false);
        }
        ns_write_unlock();
        if (err != 0 && strcmp(fstype, "tmpfs") == 0) {
            tmpfs_destroy(root);
        }
    }
    if (err != 0) {
        vnode_put(covered);
    }
    return err;
}

int vfs_umount(const char *target, int flags)
{
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    if (flags & ~(MNT_FORCE | MNT_DETACH | UMOUNT_NOFOLLOW)) {
        return -EINVAL;
    }
    struct vnode *root = NULL;
    int err = vfs_lookupat(NULL, target, !(flags & UMOUNT_NOFOLLOW), &root);
    if (err != 0) {
        return err;
    }
    ns_write_lock();
    struct mount *m = root->covers ? mount_of_root_locked(root) : NULL;
    bool lazy = (flags & MNT_DETACH) != 0;
    bool tmpfs = m && strcmp(m->fstype, "tmpfs") == 0;
    if (!m) {
        err = -EINVAL;
    } else if (m->permanent) {
        err = -EBUSY;
    } else {
        for (struct mount *o = mounts; o && err == 0; o = o->next) {
            if (o != m && o->covered && fs_root_of(o->covered) == root) {
                err = -EBUSY; // Something is mounted inside
            }
        }
        // References: the mount's own and ours. Anything else is a user.
        bool busy = __atomic_load_n(&root->refcount, __ATOMIC_RELAXED) > 2 || (tmpfs && tmpfs_busy(root));
        if (err == 0 && busy && !lazy) {
            err = -EBUSY;
        }
        lazy = lazy && busy;
    }
    struct vnode *covered = NULL;
    if (err == 0) {
        dcache_invalidate_fs(root->dev, root->fsid);
        covered = m->covered;
        dcache_invalidate_vnode(covered);
        covered->mounted = NULL;
        root->covers = NULL;
        for (struct mount **l = &mounts; *l; l = &(*l)->next) {
            if (*l == m) {
                *l = m->next;
                break;
            }
        }
        kfree(m);
        inotify_event(root, IN_UNMOUNT, 0, NULL);
    }
    ns_write_unlock();
    vnode_put(root);
    if (err == 0) {
        vnode_put(covered);
        if (tmpfs && !lazy) {
            tmpfs_destroy(root); // Nothing refers to it any more
        }
    }
    return err;
}

// fs_mutex held (procfs reads run under it)
ssize_t vfs_show_mounts_locked(char *buf, size_t size)
{
    size_t len = 0;
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    for (struct mount *m = mounts; m; m = m->next) {
        int n = vfs_dir_path_locked(m->root, path, VFS_PATH_MAX);
        if (n <= 0) {
            continue;
        }
        const char *fields[] = {m->source, " ", path, " ", m->fstype, (m->flags & MS_RDONLY) ? " ro" : " rw",
                                (m->flags & MS_NOSUID) ? ",nosuid" : "", (m->flags & MS_NODEV) ? ",nodev" : "",
                                (m->flags & MS_NOEXEC) ? ",noexec" : "", " 0 0\n"};
        for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
            for (const char *c = fields[i]; *c; c++) {
                if (len + 1 < size) {
                    buf[len++] = *c == ' ' && i == 2 ? '_' : *c; // No spaces in a path field
                }
            }
        }
    }
    kfree(path);
    return (ssize_t)len;
}

int vfs_chroot(struct vnode *dir)
{
    int err = proc_current()->group->euid != 0 ? -EPERM
              : dir->type != VNODE_DIR       ? -ENOTDIR
                                             : check_access(dir, X_OK);
    if (err == 0) {
        struct proc_group *g = proc_current()->group;
        spin_lock(&g->lock);
        struct vnode *old = g->root;
        g->root = dir;
        spin_unlock(&g->lock);
        dir = old;
    }
    vnode_put(dir);
    return err;
}

void vfs_init(void)
{
    if (vfs_mount("/dev", devfs_create_root()) != 0 ||
        vfs_mount("/tmp", tmpfs_create_root(S_ISVTX | 0777)) != 0 ||
        vfs_mount("/proc", procfs_create_root()) != 0) {
        PANIC("vfs_init: the root file system lacks /dev, /tmp, or /proc");
    }
    // Runtime state such as the display socket; older images have no /run and go without it
    (void)vfs_mount("/run", tmpfs_create_root(0755));
}

int vfs_dir_path_locked(struct vnode *dir, char *buf, size_t size)
{
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    char *name = (char *)kmalloc(VFS_NAME_MAX + 1);
    size_t pos = VFS_PATH_MAX - 1;
    path[pos] = '\0';
    int err = 0;

    struct vnode *top = process_root();
    while (dir != root_vnode && dir != top) {
        struct vnode *parent = dir->parent;
        if (!parent || !parent->ops->name_of ||
            !parent->ops->name_of(parent, dir->covers ? dir->covers : dir, name)) {
            err = -ENOENT; // Removed
            break;
        }
        size_t len = str_len(name);
        if (len + 1 > pos) {
            err = -ENAMETOOLONG;
            break;
        }
        pos -= len;
        memcpy(path + pos, name, len);
        path[--pos] = '/';
        dir = parent;
    }
    if (path[pos] == '\0') {
        path[--pos] = '/';
    }
    size_t len = VFS_PATH_MAX - pos;
    if (err == 0 && len > size) {
        err = -ERANGE;
    }
    if (err == 0) {
        memcpy(buf, path + pos, len);
        err = (int)len;
    }
    kfree(name);
    kfree(path);
    return err;
}

ssize_t vfs_show_mounts(char *buf, size_t size)
{
    ns_read_lock();
    ssize_t n = vfs_show_mounts_locked(buf, size);
    ns_read_unlock();
    return n;
}

int vfs_dir_path(struct vnode *dir, char *buf, size_t size)
{
    ns_read_lock();
    int n = vfs_dir_path_locked(dir, buf, size);
    ns_read_unlock();
    return n;
}

int vfs_getcwd(char *buf, size_t size)
{
    ns_read_lock();
    int ret = vfs_dir_path_locked(start_dir(NULL, ""), buf, size);
    ns_read_unlock();
    return ret;
}

// ===== Attributes =====

ssize_t vfs_readlink(struct vnode *vn, char *buf, size_t len)
{
    if (vn->type != VNODE_SYMLINK) {
        return -EINVAL;
    }
    if (vn->dev == DEV_PROC) {
        return vn->ops->read(vn, 0, buf, len, 0);
    }
    vfs_mutex_lock(&vn->lock);
    ssize_t n = vn->ops->read(vn, 0, buf, len, 0);
    vfs_mutex_unlock(&vn->lock);
    return n;
}

void vfs_stat(struct vnode *vn, struct linux_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_dev = vn->fsid ? vn->fsid : vn->dev; // Distinct per mount, as df expects
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = vn->nlink;
    st->st_uid = vn->uid;
    st->st_gid = vn->gid;
    st->st_rdev = vn->rdev;
    st->st_size = (int64_t)vn->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)(align_up(vn->size, 4096UL) / 512);
    st->st_atime = (int64_t)(vn->atime / 1000000000UL);
    st->st_atime_nsec = (int64_t)(vn->atime % 1000000000UL);
    st->st_mtime = (int64_t)(vn->mtime / 1000000000UL);
    st->st_mtime_nsec = (int64_t)(vn->mtime % 1000000000UL);
    st->st_ctime = (int64_t)(vn->ctime / 1000000000UL);
    st->st_ctime_nsec = (int64_t)(vn->ctime % 1000000000UL);
}

void vfs_statfs(struct vnode *vn, struct linux_statfs *st)
{
    memset(st, 0, sizeof(*st));
    st->f_bsize = st->f_frsize = 4096;
    st->f_namelen = VFS_NAME_MAX;
    if (vn->ops->statfs) {
        vn->ops->statfs(vn, st);
    }
}

// `times_now` marks an update to the current time, which only needs write permission.
int vfs_setattr(struct vnode *vn, const struct vattr *attr, bool times_now)
{
    const struct proc_group *g = proc_current()->group;
    bool owner = is_owner(vn);
    if (attr->set_mode && !owner) {
        return -EPERM;
    }
    if ((attr->set_atime || attr->set_mtime) && !owner && !(times_now && check_access(vn, W_OK) == 0)) {
        return times_now ? -EACCES : -EPERM;
    }
    if (g->euid != 0 && ((attr->set_uid && attr->uid != vn->uid) ||
                         (attr->set_gid && attr->gid != vn->gid && !(owner && in_group(g, attr->gid, true))) ||
                         ((attr->set_uid || attr->set_gid) && !owner))) {
        return -EPERM;
    }
    vfs_mutex_lock(&vn->lock);
    bool is_disk = (vn->dev == DEV_DISK);
    if (is_disk) {
        vfs_disk_tx_begin();
    }
    if (attr->set_mode) {
        vn->mode = (vn->mode & S_IFMT) | (attr->mode & 07777);
        if (g->euid != 0 && !in_group(g, vn->gid, true)) {
            vn->mode &= ~S_ISGID;
        }
    }
    if (attr->set_uid) {
        vn->uid = attr->uid;
    }
    if (attr->set_gid) {
        vn->gid = attr->gid;
    }
    if ((attr->set_uid || attr->set_gid) && vn->type == VNODE_FILE) {
        vn->mode &= ~(S_ISUID | S_ISGID);
    }
    if (attr->set_atime) {
        vn->atime = attr->atime;
    }
    if (attr->set_mtime) {
        vn->mtime = attr->mtime;
    }
    touch(vn, false);
    if (is_disk) {
        vfs_disk_tx_end();
    }
    vfs_mutex_unlock(&vn->lock);
    inotify_event(vn, IN_ATTRIB, 0, NULL);
    return 0;
}

int vfs_access(struct vnode *vn, int mode, bool effective_ids)
{
    return check_access_as(vn, mode, effective_ids);
}

int vfs_ficlone(struct vnode *src, struct vnode *dst)
{
    if (!src || !dst || src == dst || src->type != VNODE_FILE || dst->type != VNODE_FILE) {
        return -EINVAL;
    }
    if (src->dev != DEV_DISK || dst->dev != DEV_DISK) {
        return -EXDEV;
    }
    vfs_sync_pages(src);
    if (src->ino < dst->ino) {
        vfs_mutex_lock(&src->lock);
        vfs_mutex_lock(&dst->lock);
    } else {
        vfs_mutex_lock(&dst->lock);
        vfs_mutex_lock(&src->lock);
    }
    int err = 0;
    if (dst->running > 0) {
        err = -ETXTBSY;
    } else if (dst->seals & F_SEAL_WRITE) {
        err = -EPERM;
    } else {
        cache_drop_from(dst, 0);
        err = vfs_disk_clone(src, dst);
    }
    if (src->ino < dst->ino) {
        vfs_mutex_unlock(&dst->lock);
        vfs_mutex_unlock(&src->lock);
    } else {
        vfs_mutex_unlock(&src->lock);
        vfs_mutex_unlock(&dst->lock);
    }
    return err;
}

int vfs_truncate(struct vnode *vn, size_t new_size)
{
    if (vn->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (vn->type != VNODE_FILE || !vn->ops->truncate) {
        return -EINVAL;
    }
    vfs_mutex_lock(&vn->lock);
    bool is_disk = (vn->dev == DEV_DISK);
    if (is_disk) {
        vfs_disk_tx_begin();
    }
    int ret = vn->running ? -ETXTBSY : truncate_file(vn, new_size);
    if (ret == 0) {
        touch(vn, true);
    }
    if (is_disk) {
        vfs_disk_tx_end();
    }
    vfs_mutex_unlock(&vn->lock);
    if (ret == 0) {
        inotify_event(vn, IN_MODIFY, 0, NULL);
    }
    return ret;
}

// ===== Open files =====

struct file *vfs_file_from_vnode(struct vnode *vn, int flags)
{
    struct file *f = (struct file *)kzalloc(sizeof(struct file));
    f->vnode = vn;
    f->flags = flags & ~(O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_CLOEXEC);
    f->refcount = 1;
    f->rights = CAP_ALL;
    return f;
}

struct file *vfs_dup(struct file *f)
{
    if (f) {
        __atomic_fetch_add(&f->refcount, 1, __ATOMIC_RELAXED);
    }
    return f;
}

struct file *vfs_tryget(struct file *f)
{
    int refs = __atomic_load_n(&f->refcount, __ATOMIC_RELAXED);
    while (refs > 0) {
        if (__atomic_compare_exchange_n(&f->refcount, &refs, refs + 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
            return f;
        }
    }
    return NULL;
}

void vfs_close(struct file *f)
{
    if (!f) {
        return;
    }
    struct vnode *vn = f->vnode;
    // `f` may be gone after the decrement
    void (*unref)(void) = vn->ops && vn->ops->unref && (!vn->ops->unref_wanted || vn->ops->unref_wanted(vn))
                              ? vn->ops->unref : NULL;
    if (__atomic_sub_fetch(&f->refcount, 1, __ATOMIC_ACQ_REL) > 0) {
        if (unref) {
            unref();
        }
        return;
    }
    if (__atomic_load_n(&f->epitems, __ATOMIC_ACQUIRE)) {
        epoll_file_closed(f);
    }
    if (vn->locks) {
        lock_release_file(vn, f);
    }
    if ((vn->type == VNODE_FILE || vn->type == VNODE_DIR) && !(f->flags & O_PATH)) {
        inotify_event(vn, (f->flags & O_ACCMODE) == O_RDONLY ? IN_CLOSE_NOWRITE : IN_CLOSE_WRITE, 0, NULL);
    }
    if (vn->type == VNODE_PIPE && !(f->flags & O_PATH)) {
        pipe_close_end(vn, f->flags);
    } else if (vn->ops && vn->ops->close && !(f->flags & O_PATH)) {
        vn->ops->close(vn);
    }
    vnode_put(vn);
    kfree(f);
}

static int open_mask(int flags)
{
    int acc = flags & O_ACCMODE;
    int mask = acc == O_RDONLY ? R_OK : acc == O_WRONLY ? W_OK : R_OK | W_OK;
    return (flags & O_TRUNC) ? mask | W_OK : mask;
}

// Find or create the file to open. Returns a referenced vnode.
static int open_locked(struct vnode *at, const char *path, int flags, uint32_t mode, struct vnode **out)
{
    struct walk w;
    bool exclusive = (flags & O_CREAT) && (flags & O_EXCL);
    int err = walk_path(at, path, !exclusive && !(flags & O_NOFOLLOW), &w);
    if (err != 0) {
        return err;
    }
    struct vnode *vn = w.vn;
    if (!vn) {
        if (!(flags & O_CREAT)) {
            return -ENOENT;
        }
        if (w.must_be_dir) {
            return -EISDIR;
        }
        err = create_node(&w, S_IFREG | (mode & 07777), NULL, &vn);
        if (err == 0) {
            *out = vnode_get(vn);
        }
        return err;
    }
    if (exclusive) {
        return -EEXIST;
    }
    if (flags & O_PATH) {
        *out = vnode_get(vn);
        return (flags & O_DIRECTORY) && vn->type != VNODE_DIR ? -ENOTDIR : 0;
    }
    if (vn->type == VNODE_SYMLINK) {
        return -ELOOP;
    }
    if ((flags & O_DIRECTORY) && vn->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    if (vn->type == VNODE_DIR && ((flags & O_CREAT) || (open_mask(flags) & W_OK))) {
        return -EISDIR;
    }
    if (vn->type == VNODE_SOCKET) {
        return -ENXIO;
    }
    err = check_access(vn, open_mask(flags));
    if (err == 0 && vn->running && (open_mask(flags) & W_OK)) {
        err = -ETXTBSY;
    }
    if (err == 0 && (flags & O_TRUNC) && vn->type == VNODE_FILE) {
        vfs_mutex_lock(&vn->lock);
        if (vn->size > 0) {
            bool is_disk = (vn->dev == DEV_DISK);
            if (is_disk) {
                vfs_disk_tx_begin();
            }
            err = truncate_file(vn, 0);
            if (err == 0) {
                touch(vn, true);
            }
            if (is_disk) {
                vfs_disk_tx_end();
            }
        }
        vfs_mutex_unlock(&vn->lock);
    }
    if (err == 0) {
        *out = vnode_get(vn);
    }
    return err;
}

// Remember the absolute path of a regular file the first time it is opened under its own name,
// not through a symbolic link.
static void note_path_locked(struct vnode *vn, struct vnode *at, const char *path)
{
    if (vn->type != VNODE_FILE || vn->path || vn->dev == DEV_PROC) { // procfs recycles its nodes
        return;
    }
    struct walk w;
    if (walk_path(at, path, false, &w) != 0 || w.vn != vn) {
        return;
    }
    char *buf = (char *)kmalloc(VFS_PATH_MAX + VFS_NAME_MAX + 2);
    int len = vfs_dir_path_locked(w.dir, buf, VFS_PATH_MAX);
    if (len > 0) {
        vfs_mutex_lock(&vn->lock);
        if (!vn->path) {
            size_t end = (size_t)len - 1;
            if (end > 1) {
                buf[end++] = '/';
            }
            size_t n = str_len(w.last) + 1;
            memcpy(buf + end, w.last, n);
            vn->path = (char *)kmalloc(end + n);
            memcpy(vn->path, buf, end + n);
        }
        vfs_mutex_unlock(&vn->lock);
    }
    kfree(buf);
}

int vfs_openat(struct vnode *at, const char *path, int flags, uint32_t mode, struct file **out)
{
    struct vnode *vn = NULL;
    bool may_create = (flags & O_CREAT) != 0;
    if (may_create) {
        ns_write_lock();
    } else {
        ns_read_lock();
    }
    int err = open_locked(at, path, flags, mode, &vn);
    if (err == 0) {
        note_path_locked(vn, at, path);
    }
    if (may_create) {
        ns_write_unlock();
    } else {
        ns_read_unlock();
    }
    if (err != 0) {
        return err;
    }

    // A device node outside /dev opens the device of its number.
    if (vn->type == VNODE_CHARDEV && (vn->dev == DEV_DISK || vn->dev == DEV_TMPFS) && !(flags & O_PATH)) {
        struct vnode *dev = devfs_find(vn->mode & S_IFMT, vn->rdev);
        vnode_put(vn);
        if (!dev) {
            return -ENXIO;
        }
        vn = dev;
    }
    if ((vn->type == VNODE_FILE || vn->type == VNODE_DIR) && !(flags & O_PATH)) {
        inotify_event(vn, IN_OPEN, 0, NULL);
    }
    if (vn->type == VNODE_FD && !(flags & O_PATH)) {
        struct file *f = proc_fd_ref((int)vn->rdev);
        vnode_put(vn);
        if (!f) {
            return -ENOENT;
        }
        int have = f->flags & O_ACCMODE;
        if (have != O_RDWR && have != (flags & O_ACCMODE)) {
            vfs_close(f);
            return -EACCES;
        }
        *out = f;
        return 0;
    }
    if (vn->type == VNODE_PIPE && !(flags & O_PATH)) {
        err = pipe_open_fifo(vn, flags);
        if (err != 0) {
            vnode_put(vn);
            return err;
        }
    }
    if (vn->ops->open && !(flags & O_PATH)) {
        err = vn->ops->open(&vn, flags);
        if (err != 0) {
            vnode_put(vn);
            return err;
        }
    }
    *out = vfs_file_from_vnode(vn, flags);
    return 0;
}

// Files whose I/O runs under vn->lock. /proc is excluded because reading procfs entries
// can call vfs_dir_path() / vfs_show_mounts() which acquire ns_lock (Level 1).
static bool is_fs_vnode(const struct vnode *vn)
{
    return (vn->type == VNODE_FILE || vn->type == VNODE_DIR) && vn->dev != DEV_PROC;
}

// Devices with memory that can be mapped (/dev/fb0) also have file positions.
bool vfs_seekable_device(const struct vnode *vn)
{
    return vn->type == VNODE_CHARDEV && vn->ops->get_page;
}

ssize_t vfs_pread(struct file *f, void *buf, size_t len, size_t offset)
{
    struct vnode *vn = f->vnode;
    if ((f->flags & O_ACCMODE) == O_WRONLY || (f->flags & O_PATH)) {
        return -EBADF;
    }
    if (vn->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (vn->type == VNODE_PIPE) {
        return pipe_read(vn, 0, buf, len, f->flags);
    }
    if (!vn->ops->read) {
        return -EINVAL;
    }
    if (!is_fs_vnode(vn)) {
        return vn->ops->read(vn, offset, buf, len, f->flags);
    }
    vfs_mutex_lock(&vn->lock);
    ssize_t n = 0;
    if (vn->dev == DEV_DISK && vn->type == VNODE_FILE) {
        if (offset < vn->size) {
            size_t avail = vn->size - offset;
            size_t want = len < avail ? len : avail;
            size_t done = 0;
            while (done < want) {
                size_t pos = offset + done;
                size_t pg = pos / PAGE_SIZE;
                size_t pg_off = pos % PAGE_SIZE;
                size_t chunk = PAGE_SIZE - pg_off;
                if (chunk > want - done) {
                    chunk = want - done;
                }
                uint8_t *page = NULL;
                if (cache_load(vn, pg, &page) != 0) {
                    // Low memory: finish the remainder directly from disk.
                    ssize_t r = vn->ops->read(vn, pos, (uint8_t *)buf + done, want - done, f->flags);
                    if (r > 0) {
                        cache_overlay(vn, pos, (uint8_t *)buf + done, (size_t)r, false);
                        done += (size_t)r;
                    } else if (done == 0) {
                        n = r;
                    }
                    break;
                }
                memcpy((uint8_t *)buf + done, page + pg_off, chunk);
                done += chunk;
            }
            if (n == 0) {
                n = (ssize_t)done;
            }
        }
    } else {
        n = vn->ops->read(vn, offset, buf, len, f->flags);
        if (n > 0) {
            cache_overlay(vn, offset, (uint8_t *)buf, (size_t)n, false);
        }
    }
    // Like Linux's relatime: record only the first access after a modification.
    if (n > 0 && vn->atime <= vn->mtime) {
        vn->atime = realtime_ns();
        sync_vnode(vn);
    }
    vfs_mutex_unlock(&vn->lock);
    return n;
}

// RLIMIT_FSIZE for a write of `*len` bytes at `offset` to a regular file: shortens the write to
// end at the limit, or raises SIGXFSZ and returns -EFBIG when nothing of it fits
int vfs_fsize_limit(size_t offset, size_t *len)
{
    struct process *p = proc_current();
    if (!p || !p->group) {
        return 0;
    }
    uint64_t lim = proc_rlimit_cur(p->group, RLIMIT_FSIZE);
    if (lim == PROC_RLIM_INFINITY || (uint64_t)offset + *len <= lim) {
        return 0;
    }
    if ((uint64_t)offset >= lim) {
        proc_send_thread_signal(p->tgid, p->pid, SIGXFSZ);
        return -EFBIG;
    }
    *len = (size_t)(lim - offset);
    return 0;
}

static ssize_t write_at(struct file *f, const void *buf, size_t len, size_t *offset, bool append)
{
    struct vnode *vn = f->vnode;
    if ((f->flags & O_ACCMODE) == O_RDONLY || (f->flags & O_PATH)) {
        return -EBADF;
    }
    if (vn->type == VNODE_PIPE) {
        return pipe_write(vn, 0, buf, len, f->flags);
    }
    if (!vn->ops->write) {
        return -EINVAL;
    }
    if (!is_fs_vnode(vn)) {
        ssize_t n = vn->ops->write(vn, *offset, buf, len, f->flags);
        if (n > 0 && (vn->type == VNODE_FILE || vfs_seekable_device(vn))) {
            *offset += (size_t)n;
        }
        return n;
    }
    vfs_mutex_lock(&vn->lock);
    bool is_disk = (vn->dev == DEV_DISK);
    if (is_disk) {
        vfs_disk_tx_begin();
    }
    if (append) {
        *offset = vn->size;
    }
    ssize_t n = vn->type == VNODE_FILE && len > 0 ? vfs_fsize_limit(*offset, &len) : 0;
    if (n == 0) {
        n = vn->ops->write(vn, *offset, buf, len, f->flags);
    }
    if (n > 0) {
        cache_overlay(vn, *offset, (uint8_t *)(uintptr_t)buf, (size_t)n, true);
        *offset += (size_t)n;
        if (proc_current()->group->euid != 0) {
            vn->mode &= ~(S_ISUID | S_ISGID);
        }
        touch(vn, true);
    }
    if (is_disk) {
        vfs_disk_tx_end();
    }
    vfs_mutex_unlock(&vn->lock);
    if (n > 0) {
        inotify_event(vn, IN_MODIFY, 0, NULL);
    }
    return n;
}

ssize_t vfs_pwrite(struct file *f, const void *buf, size_t len, size_t offset)
{
    return write_at(f, buf, len, &offset, false);
}

ssize_t vfs_read(struct file *f, void *buf, size_t len)
{
    ssize_t n = vfs_pread(f, buf, len, f->offset);
    if (n > 0 && (f->vnode->type == VNODE_FILE || vfs_seekable_device(f->vnode))) {
        f->offset += (size_t)n;
    }
    return n;
}

ssize_t vfs_write(struct file *f, const void *buf, size_t len)
{
    return write_at(f, buf, len, &f->offset, (f->flags & O_APPEND) != 0);
}

int64_t vfs_lseek(struct file *f, int64_t offset, int whence)
{
    if (f->vnode->type != VNODE_FILE && f->vnode->type != VNODE_DIR &&
        !vfs_seekable_device(f->vnode)) {
        return -ESPIPE;
    }
    int64_t base;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = (int64_t)f->offset;
        break;
    case SEEK_END:
        base = (int64_t)f->vnode->size;
        break;
    default:
        return -EINVAL;
    }
    int64_t pos;
    if (__builtin_add_overflow(base, offset, &pos)) {
        return -EOVERFLOW;
    }
    if (pos < 0) {
        return -EINVAL;
    }
    f->offset = (size_t)pos;
    return pos;
}

bool vfs_emit_dirent(void *buf, size_t len, size_t *used, uint64_t ino, int64_t next_offset,
                     uint32_t mode, const char *name, size_t name_len)
{
    size_t reclen = align_up(offsetof(struct linux_dirent64, d_name) + name_len + 1, 8);
    if (*used + reclen > len) {
        return false;
    }
    struct linux_dirent64 *de = (struct linux_dirent64 *)(void *)((uint8_t *)buf + *used);
    memset(de, 0, reclen);
    de->d_ino = ino;
    de->d_off = next_offset;
    de->d_reclen = (uint16_t)reclen;
    de->d_type = (uint8_t)((mode & S_IFMT) >> 12);
    memcpy(de->d_name, name, name_len);
    *used += reclen;
    return true;
}

ssize_t vfs_getdents64(struct file *f, void *buf, size_t len)
{
    struct vnode *vn = f->vnode;
    if (vn->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    if (f->flags & O_PATH) {
        return -EBADF;
    }
    if (vn->dev == DEV_PROC) {
        return vn->nlink == 0 ? 0 : vn->ops->getdents64(vn, &f->offset, buf, len);
    }
    vfs_mutex_lock(&vn->lock);
    ssize_t n = vn->nlink == 0 ? 0 : vn->ops->getdents64(vn, &f->offset, buf, len);
    vfs_mutex_unlock(&vn->lock);
    return n;
}

short vfs_poll_events(struct file *f, short events)
{
    const struct vnode_ops *ops = f->vnode->ops;
    if (f->flags & O_PATH) {
        return POLLNVAL;
    }
    uint32_t calls = poll_table_calls(); // Each poll operation must name what wakes a poller
    short revents;
    if (f->vnode->type == VNODE_PIPE) { // A named FIFO has the operations of its file system
        revents = pipe_poll(f->vnode, f->flags, events);
    } else if (ops && ops->poll) {
        revents = ops->poll(f->vnode, f->flags, events);
    } else {
        return (short)(events & (POLLIN | POLLOUT)); // Files and directories never block
    }
    poll_table_check(calls);
    return revents;
}

// ===== Loading executables =====

int vfs_open_program(const char *path, uint8_t *header, size_t *header_len, struct vnode **out_vn,
                     char **out_path)
{
    struct walk w;
    ns_read_lock();
    int err = walk_path(NULL, path, true, &w);
    if (err == 0 && !w.vn) {
        err = -ENOENT;
    }
    if (err != 0) {
        ns_read_unlock();
        return err;
    }
    struct vnode *vn = vnode_get(w.vn);
    char *full = (char *)kmalloc(VFS_PATH_MAX + VFS_NAME_MAX + 2);
    int len = vfs_dir_path_locked(w.dir, full, VFS_PATH_MAX);
    if (len <= 0) {
        full[0] = '\0';
    } else {
        size_t end = (size_t)len - 1;
        if (end > 1) {
            full[end++] = '/';
        }
        memcpy(full + end, w.last, str_len(w.last) + 1);
    }
    struct walk direct;
    bool named = walk_path(NULL, path, false, &direct) == 0 && direct.vn == vn; // Not via a symlink
    if (named && full[0] && vn->type == VNODE_FILE && !vn->path && vn->dev != DEV_PROC) {
        vfs_mutex_lock(&vn->lock);
        if (!vn->path) {
            size_t n = str_len(full) + 1;
            vn->path = (char *)kmalloc(n);
            memcpy(vn->path, full, n);
        }
        vfs_mutex_unlock(&vn->lock);
    }
    ns_read_unlock();
    err = vn->type != VNODE_FILE ? -EACCES : check_access(vn, X_OK);
    if (err == 0) {
        vfs_mutex_lock(&vn->lock);
        ssize_t n = vn->ops->read(vn, 0, header, PAGE_SIZE, 0);
        vfs_mutex_unlock(&vn->lock);
        *header_len = n > 0 ? (size_t)n : 0;
        err = n < 0 ? (int)n : n == 0 ? -ENOEXEC : 0;
    }
    if (err != 0) {
        kfree(full);
        vnode_put(vn);
        return err;
    }
    *out_vn = vn;
    *out_path = full;
    return 0;
}
