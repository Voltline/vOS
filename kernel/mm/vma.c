// FILE: kernel/mm/vma.c
// User address spaces: mapped regions, demand paging, copy-on-write, and shared mappings
//
// A page table entry of a user page is in one of three states:
//   0                  not populated; the first access faults it in
//   valid              accessible; PTE_W is only set on pages this address space may modify
//   non-zero, !PTE_V   populated but inaccessible (PROT_NONE)
// Each populated entry holds a reference to its page. A private page with other references is
// mapped read-only and copied when it is written.

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "swap.h"
#include "syscall.h"
#include "vfs.h"
#include "refault.h"

// Leave this many pages to the kernel, which cannot recover from running out.
#define USER_RESERVE_PAGES 1024UL
#define MM_FAULT_DRY_ROUNDS 3  // Rounds that free nothing before a process is killed
#define MM_FAULT_MAX_ROUNDS 64 // However much reclaim frees, a fault ends
// Pages mapped around a fault on a file mapping
#define FAULT_AROUND 16UL
// Internal fault return value indicating physical memory exhaustion (triggers victim selection).
#define FAULT_OOM (-1)
// Regions an address space may have, as Linux's default vm.max_map_count
#define MAX_MAP_COUNT 65530

struct vma {
    struct vma *next; // Sorted by address
    vaddr_t start;
    vaddr_t end;
    int prot;
    bool shared;
    bool may_write;  // mprotect() may grant write access
    bool committed;  // Counted in committed_pages
    bool program;    // Part of an executable, which must not be written to meanwhile
    int8_t hugepage; // 0 = auto promote, 1 = MADV_HUGEPAGE, -1 = MADV_NOHUGEPAGE
    bool locked;     // mlock(): kept resident, never reclaimed or swapped
    struct vnode *vn; // Referenced; NULL for private anonymous memory
    uint64_t offset;  // File position of `start`
    vaddr_t file_end; // Bytes from here on read as zero, not as file contents
};

struct mm {
    struct mutex lock;
    paddr_t root_pt;
    struct vma *vmas;
    vaddr_t brk_base;
    vaddr_t brk_cur;
    size_t mapped_pages;
    size_t resident_pages;
    uint32_t id; // Distinguishes private futexes
    vaddr_t mmap_base; // Where mmap() starts looking for free space; randomized per exec
    uint64_t minflt;   // Pages mapped in by faults
    size_t peak_resident;
    uint64_t rlim_data_cur, rlim_data_max;
    uint64_t rlim_as_cur, rlim_as_max;
    int users;   // References: the process, and tracers or /proc readers meanwhile
    vaddr_t reclaim_cursor;
    vaddr_t age_cursor;
    struct refault_cache recent;
    vaddr_t last_anon_va;
    bool lock_future; // mlockall(MCL_FUTURE): new mappings are locked
    size_t map_count; // Regions in `vmas`
    struct mm *list_next, *list_prev; // all_mms, for reclaiming mapped file pages
};

static uint64_t committed_pages;
static uint32_t next_mm_id;
static paddr_t sigtramp_page;
static uint64_t stat_anon_refaults, stat_anon_skipped, stat_anon_fallbacks;
// How long a page restored from swap is passed over by short reclaim probes
static uint64_t refault_window_ns = REFAULT_WINDOW_MS * 1000000ULL;
static uint64_t stat_anon_scanned, stat_anon_aged, stat_anon_freed, stat_reclaim_ns;
static uint64_t stat_reclaim_unmapped; // File pages unmapped so that reclaim could free them
static uint64_t stat_anon_batch_faults;
static uint64_t stat_anon_batch_pages;

// Every address space, for mm_unmap_file_pages(). An address space is on the list from the end
// of mm_create() until its last reference goes; mm_destroy() then waits for its lock, so a
// reclaimer that took the lock while it was listed finishes first.
static struct spinlock all_mms_lock = SPINLOCK_INIT("all_mms");
static struct mm *all_mms;

// Huge-page accounting (/proc/vos/mm)
static uint64_t stat_huge_active;
static uint64_t stat_huge_anon_faults;
static uint64_t stat_huge_dev_faults;
static uint64_t stat_huge_splits;

// Memory pressure & OOM accounting (/proc/vos/mempressure)
static int mempressure_chan;
static struct spinlock oom_wait_lock = SPINLOCK_INIT("oom_wait");
static int oom_wait_chan;
static uint32_t mempressure_level;
static uint64_t mempressure_events;
static uint64_t stat_oom_kills;
static int last_oom_pid;
static size_t last_oom_rss_pages;
static char last_oom_comm[16];

// ===== Pages =====

#define ANON_FAULT_BATCH 16UL
#define ANON_STACK_BATCH 8UL

static paddr_t alloc_user_page(void)
{
    // Reclaim until there is room again, not just once: one round may free little.
    while (!pmm_free_pages_at_least(USER_RESERVE_PAGES) && vfs_shrink_page_cache(256) > 0) {
    }
    if (!pmm_free_pages_at_least(USER_RESERVE_PAGES)) {
        return 0;
    }
    return alloc_pages_try(1);
}

static size_t alloc_user_pages_batch(paddr_t *out, size_t count)
{
    if (count == 0) {
        return 0;
    }
    while (!pmm_free_pages_at_least(USER_RESERVE_PAGES + count) && vfs_shrink_page_cache(256) > 0) {
    }
    if (!pmm_free_pages_at_least(USER_RESERVE_PAGES + 1)) {
        return 0;
    }
    if (!pmm_free_pages_at_least(USER_RESERVE_PAGES + count)) {
        size_t avail = pmm_free_pages();
        if (avail <= USER_RESERVE_PAGES) {
            return 0;
        }
        size_t room = avail - USER_RESERVE_PAGES;
        count = room < count ? room : count;
    }
    return alloc_pages_batch_try(out, count);
}

static paddr_t alloc_user_huge_page(void)
{
    while (!pmm_free_pages_at_least(USER_RESERVE_PAGES + HUGE_PAGE_PAGES) && vfs_shrink_page_cache(512) > 0) {
    }
    if (!pmm_free_pages_at_least(USER_RESERVE_PAGES + HUGE_PAGE_PAGES)) {
        return 0;
    }
    return alloc_huge_page_try();
}

static bool commit(size_t pages)
{
    // Leave room for what commitments do not count: page tables, mapped program text, and the
    // kernel. Page tables alone grow with the memory committed, so the margin grows with RAM.
    // A swap area holds committed pages too, so it raises the limit; the margin stays with RAM.
    uint64_t ram = pmm_total_pages();
    uint64_t total = ram + swap_disk_total_pages();
    uint64_t limit = total - 4 * USER_RESERVE_PAGES - ram / 16;
    if (__atomic_add_fetch(&committed_pages, pages, __ATOMIC_RELAXED) > limit) {
        __atomic_sub_fetch(&committed_pages, pages, __ATOMIC_RELAXED);
        return false;
    }
    return true;
}

static void uncommit(size_t pages)
{
    __atomic_sub_fetch(&committed_pages, pages, __ATOMIC_RELAXED);
}

// ===== Page tables =====

static size_t vpn(vaddr_t va, int level)
{
    return (va >> (PAGE_SHIFT + level * 9)) & 0x1ff;
}

static inline bool l1_is_huge(uint64_t e)
{
    return e != 0 && (!pte_valid(e) || pte_is_leaf(e));
}

static bool all_subpages_exclusive(paddr_t base_pa)
{
    for (size_t i = 0; i < HUGE_PAGE_PAGES; i++) {
        if (page_refs(base_pa + i * PAGE_SIZE) != 1) {
            return false;
        }
    }
    return true;
}

static uint64_t *pte_l1_walk(paddr_t root, vaddr_t va, bool create)
{
    uint64_t *l2 = (uint64_t *)(uintptr_t)root;
    uint64_t *e2 = &l2[vpn(va, 2)];
    if (*e2 == 0) {
        paddr_t table = create ? alloc_user_page() : 0;
        if (table == 0) {
            return NULL;
        }
        *e2 = pte_table(table);
    }
    uint64_t *l1 = (uint64_t *)(uintptr_t)pte_pa(*e2);
    return &l1[vpn(va, 1)];
}

static uint64_t *pte_walk(paddr_t root, vaddr_t va, bool create)
{
    uint64_t *pt = (uint64_t *)(uintptr_t)root;
    for (int level = 2; level > 0; level--) {
        uint64_t *e = &pt[vpn(va, level)];
        if (*e == 0) {
            paddr_t table = create ? alloc_user_page() : 0;
            if (table == 0) {
                return NULL;
            }
            *e = pte_table(table);
        } else if (level == 1 && l1_is_huge(*e)) {
            PANIC("pte_walk: encountered hugepage at level 1 for va=%lx", va);
        }
        pt = (uint64_t *)(uintptr_t)pte_pa(*e);
    }
    return &pt[vpn(va, 0)];
}

// Next address at or after `va` whose lowest-level table exists, or `end`.
static vaddr_t skip_unpopulated(paddr_t root, vaddr_t va, vaddr_t end)
{
    while (va < end) {
        uint64_t *l2 = (uint64_t *)(uintptr_t)root;
        uint64_t e = l2[vpn(va, 2)];
        if (e == 0) {
            va = (va | ((1UL << 30) - 1)) + 1;
            continue;
        }
        uint64_t *l1 = (uint64_t *)(uintptr_t)pte_pa(e);
        if (l1[vpn(va, 1)] == 0) {
            va = (va | ((1UL << 21) - 1)) + 1;
            continue;
        }
        return va;
    }
    return end;
}

// Visit every populated entry in a range.
#define FOR_EACH_PTE(mm, va, pte, from, to)                                                  \
    for (vaddr_t va = skip_unpopulated((mm)->root_pt, (from), (to)); va < (to);              \
         va = (va + PAGE_SIZE) % (1UL << 21) ? va + PAGE_SIZE                                \
                                             : skip_unpopulated((mm)->root_pt, va + PAGE_SIZE, (to))) \
        for (uint64_t *pte = pte_walk((mm)->root_pt, va, false); pte && *pte; pte = NULL)

static uint64_t make_pte_flags(int prot, bool writable)
{
    uint64_t flags = PTE_U | PTE_A;
    if (prot != PROT_NONE) {
        flags |= PTE_V | PTE_R; // Neither write-only nor execute-only pages are supported
        if (prot & PROT_EXEC) {
            flags |= PTE_X;
        }
        if ((prot & PROT_WRITE) && writable) {
            flags |= PTE_W | PTE_D;
        }
    }
    return flags;
}

static uint64_t make_pte(paddr_t pa, int prot, bool writable)
{
    return pte_make(pa, make_pte_flags(prot, writable));
}

static uint64_t make_huge_pte(paddr_t pa, int prot, bool writable)
{
    return pte_make_huge(pa, make_pte_flags(prot, writable));
}

static bool is_current(const struct mm *mm)
{
    const struct proc_group *g = proc_current()->group;
    return g && g->mm == mm;
}

// Make changed or removed entries visible to every hart that may be using them.
static void flush_tlb(const struct mm *mm)
{
    vmm_asid_flush(mm->root_pt);
}

static bool split_huge_pte(struct mm *mm, uint64_t *l1e, bool can_fail)
{
    uint64_t entry = *l1e;
    paddr_t base_pa = pte_pa(entry);
    uint64_t flags = pte_flags(entry);
    paddr_t l0_pa = can_fail ? alloc_pages_try(1) : alloc_page();
    if (l0_pa == 0) {
        return false;
    }
    uint64_t *l0 = (uint64_t *)(uintptr_t)l0_pa;
    for (size_t i = 0; i < HUGE_PAGE_PAGES; i++) {
        l0[i] = pte_make(base_pa + i * PAGE_SIZE, flags);
    }
    arch_mb();
    *l1e = pte_table(l0_pa);
    flush_tlb(mm);
    __atomic_sub_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_huge_splits, 1, __ATOMIC_RELAXED);
    return true;
}

// Promote a populated L0 table covering a full 2 MiB private anonymous VMA range into a huge page.
static bool promote_huge_pte(struct mm *mm, struct vma *v, uint64_t *l1e)
{
    if (!l1e || *l1e == 0 || l1_is_huge(*l1e)) {
        return false;
    }
    paddr_t l0_pa = pte_pa(*l1e);
    uint64_t *l0 = (uint64_t *)(uintptr_t)l0_pa;
    size_t populated = 0;
    for (size_t i = 0; i < HUGE_PAGE_PAGES; i++) {
        if (l0[i] == 0) {
            continue;
        }
        if (!pte_valid(l0[i]) || page_refs(pte_pa(l0[i])) != 1) {
            return false;
        }
        populated++;
    }
    if (populated < 384) {
        return false;
    }
    paddr_t hpa = alloc_user_huge_page();
    if (hpa == 0) {
        return false;
    }
    for (size_t i = 0; i < HUGE_PAGE_PAGES; i++) {
        if (l0[i] != 0) {
            memcpy((void *)(uintptr_t)(hpa + i * PAGE_SIZE),
                   (const void *)(uintptr_t)pte_pa(l0[i]), PAGE_SIZE);
        }
    }
    arch_mb();
    if (v->prot & PROT_EXEC) {
        arch_code_written(hpa, HUGE_PAGE_SIZE);
    }
    *l1e = make_huge_pte(hpa, v->prot, (v->prot & PROT_WRITE) != 0);
    flush_tlb(mm);
    if (is_current(mm) && (v->prot & PROT_EXEC)) {
        smp_sync_instructions();
    }
    for (size_t i = 0; i < HUGE_PAGE_PAGES; i++) {
        if (l0[i] != 0) {
            free_page(pte_pa(l0[i]));
        }
    }
    free_page(l0_pa);
    mm->resident_pages += HUGE_PAGE_PAGES - populated;
    mm->peak_resident = mm->resident_pages > mm->peak_resident ? mm->resident_pages : mm->peak_resident;
    __atomic_add_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_huge_anon_faults, 1, __ATOMIC_RELAXED);
    return true;
}

// Drop the pages of a range. Pages are released only once no hart can reach them.
static void zap_range(struct mm *mm, vaddr_t from, vaddr_t to)
{
    refault_forget(&mm->recent, from, to);
    paddr_t batch[64];
    size_t n = 0;
    vaddr_t va = from;
    while (va < to) {
        vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
        vaddr_t hend = hbase + HUGE_PAGE_SIZE;
        uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
        if (!l1e || *l1e == 0) {
            va = hend;
            continue;
        }
        if (l1_is_huge(*l1e)) {
            if (va == hbase && hend <= to) {
                paddr_t hpa = pte_pa(*l1e);
                *l1e = 0;
                mm->resident_pages -= HUGE_PAGE_PAGES;
                __atomic_sub_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
                flush_tlb(mm);
                if (n > 0) {
                    free_pages_batch(batch, n);
                    n = 0;
                }
                free_pages(hpa, HUGE_PAGE_PAGES);
                va = hend;
                continue;
            }
            split_huge_pte(mm, l1e, false);
        }
        uint64_t *l0 = (uint64_t *)(uintptr_t)pte_pa(*l1e);
        vaddr_t chunk_end = hend < to ? hend : to;
        for (; va < chunk_end; va += PAGE_SIZE) {
            uint64_t *pte = &l0[vpn(va, 0)];
            if (*pte == 0) {
                continue;
            }
            if (pte_is_swap(*pte)) {
                unsigned stype = pte_swap_type(*pte);
                uint32_t sslot = pte_swap_slot(*pte);
                *pte = 0;
                swap_put(stype, sslot);
                continue;
            }
            batch[n++] = pte_pa(*pte);
            *pte = 0;
            mm->resident_pages--;
            if (n == 64) {
                flush_tlb(mm);
                free_pages_batch(batch, n);
                n = 0;
            }
        }
    }
    if (n > 0) {
        flush_tlb(mm);
        free_pages_batch(batch, n);
    }
}

// ===== Regions =====

static size_t vma_pages(const struct vma *v)
{
    return (v->end - v->start) / PAGE_SIZE;
}

static struct vma *find_vma(struct mm *mm, vaddr_t va)
{
    for (struct vma *v = mm->vmas; v && v->start <= va; v = v->next) {
        if (va < v->end) {
            return v;
        }
    }
    return NULL;
}

static void insert_vma(struct mm *mm, struct vma *v)
{
    struct vma **pp = &mm->vmas;
    while (*pp && (*pp)->start < v->start) {
        pp = &(*pp)->next;
    }
    v->next = *pp;
    *pp = v;
    mm->mapped_pages += vma_pages(v);
    mm->map_count++;
}

// Shared mappings that may write to their file, for F_SEAL_WRITE
static void count_writer(const struct vma *v, int delta)
{
    if (v->vn && v->shared && v->may_write) {
        __atomic_add_fetch(&v->vn->shared_writers, delta, __ATOMIC_RELAXED);
    }
}

static struct vma *copy_vma(const struct vma *v)
{
    struct vma *c = (struct vma *)kmalloc(sizeof(*c));
    *c = *v;
    c->next = NULL;
    if (c->vn) {
        vnode_get(c->vn);
        if (c->program) {
            __atomic_fetch_add(&c->vn->running, 1, __ATOMIC_RELAXED);
        }
    }
    count_writer(c, 1);
    return c;
}

static void free_vma(struct vma *v)
{
    if (v->committed) {
        uncommit(vma_pages(v));
    }
    count_writer(v, -1);
    if (v->vn) {
        if (v->program) {
            __atomic_sub_fetch(&v->vn->running, 1, __ATOMIC_RELAXED);
        }
        vnode_put(v->vn);
    }
    kfree(v);
}

// Make `at` a boundary between regions. Commit accounting is unaffected.
static void split_at(struct mm *mm, vaddr_t at)
{
    struct vma *v = find_vma(mm, at);
    if (!v || v->start == at) {
        return;
    }
    struct vma *tail = copy_vma(v);
    tail->start = at;
    tail->offset += at - v->start;
    v->end = at;
    tail->next = v->next;
    v->next = tail;
    mm->map_count++;
}

static void unmap_locked(struct mm *mm, vaddr_t from, vaddr_t to)
{
    split_at(mm, from);
    split_at(mm, to);
    struct vma **pp = &mm->vmas;
    while (*pp) {
        struct vma *v = *pp;
        if (v->start < from || v->end > to) {
            pp = &v->next;
            continue;
        }
        zap_range(mm, v->start, v->end);
        *pp = v->next;
        mm->mapped_pages -= vma_pages(v);
        mm->map_count--;
        if (v->shared && v->vn) {
            vfs_sync_pages(v->vn);
        }
        free_vma(v);
    }
}

static bool is_free(struct mm *mm, vaddr_t start, vaddr_t end)
{
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (v->start < end && start < v->end) {
            return false;
        }
    }
    return true;
}

// User addresses exclude the zero page, the kernel's windows, and the signal trampoline.
static bool user_range_ok(vaddr_t start, size_t len)
{
    vaddr_t end = start + len;
    return start >= PAGE_SIZE && end > start && end <= USER_STACK_TOP &&
           (end <= USER_BRK_LIMIT || start >= USER_MMAP_BASE);
}

static vaddr_t find_gap_in(struct mm *mm, vaddr_t lo, vaddr_t hi, size_t len)
{
    if (len >= HUGE_PAGE_SIZE) {
        vaddr_t at = align_up(lo, HUGE_PAGE_SIZE);
        for (struct vma *v = mm->vmas; v && at + len <= hi; v = v->next) {
            if (v->end <= at) {
                continue;
            }
            if (v->start >= at && v->start - at >= len) {
                if (user_range_ok(at, len)) {
                    return at;
                }
                break;
            }
            if (v->end > at) {
                at = align_up(v->end, HUGE_PAGE_SIZE);
            }
        }
        if (at + len > at && at + len <= hi && user_range_ok(at, len)) {
            return at;
        }
    }
    vaddr_t at = lo;
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (v->end <= at) {
            continue;
        }
        if (v->start >= at && v->start - at >= len) {
            break;
        }
        if (v->end > at) {
            at = v->end;
        }
        if (at >= hi) {
            return 0;
        }
    }
    return at + len > at && at + len <= hi && user_range_ok(at, len) ? at : 0;
}

static vaddr_t find_gap(struct mm *mm, size_t len)
{
    vaddr_t at = find_gap_in(mm, mm->mmap_base, USER_STACK_TOP, len);
    if (at) {
        return at;
    }
    if (mm->mmap_base > USER_MMAP_BASE) {
        at = find_gap_in(mm, USER_MMAP_BASE, mm->mmap_base, len);
        if (at) {
            return at;
        }
    }
    if (mm->brk_cur >= PAGE_SIZE) {
        vaddr_t brk_end = align_up(mm->brk_cur, PAGE_SIZE);
        if (brk_end < USER_BRK_LIMIT) {
            return find_gap_in(mm, brk_end, USER_BRK_LIMIT, len);
        }
    }
    return 0;
}

// ===== Faults =====

static int fail(int *code, int sig, int why)
{
    *code = why;
    return sig;
}

// Turn a read-only entry into a writable one, copying the page if it is private and shared
// with anyone else.
static int make_writable(struct mm *mm, struct vma *v, vaddr_t va, uint64_t *pte, int *code)
{
    (void)code;
    paddr_t pa = pte_pa(*pte);
    if (v->shared) {
        if (v->vn) {
            vfs_mark_page_dirty(v->vn, (v->offset + (va - v->start)) / PAGE_SIZE);
        }
    } else if (page_refs(pa) > 1) {
        paddr_t copy = alloc_user_page();
        if (copy == 0) {
            return FAULT_OOM;
        }
        memcpy((void *)(uintptr_t)copy, (const void *)(uintptr_t)pa, PAGE_SIZE);
        *pte = make_pte(copy, v->prot, true);
        flush_tlb(mm);
        free_page(pa);
        return 0;
    }
    *pte = make_pte(pa, v->prot, true);
    flush_tlb(mm);
    return 0;
}

static void set_pte_nosync(struct mm *mm, uint64_t *pte, uint64_t value, bool *wrote_exec)
{
    bool was_valid = pte_valid(*pte);
    bool is_exec = (pte_flags(value) & PTE_X) != 0;
    if (is_exec) {
        arch_code_written(pte_pa(value), PAGE_SIZE);
    }
    arch_mb();
    *pte = value;
    arch_mb();
    mm->resident_pages++;
    mm->minflt++;
    mm->peak_resident = mm->resident_pages > mm->peak_resident ? mm->resident_pages : mm->peak_resident;
    if (is_exec && wrote_exec) {
        *wrote_exec = true;
    }
    if (was_valid && is_current(mm)) {
        vmm_asid_flush(mm->root_pt);
    }
}

static void set_pte(struct mm *mm, uint64_t *pte, uint64_t value)
{
    bool wrote_exec = false;
    set_pte_nosync(mm, pte, value, &wrote_exec);
    if (wrote_exec && is_current(mm)) {
        smp_sync_instructions();
    }
}

// Map file pages around `va`. Pages go in read-only unless a shared one is being written.
// mm_unmap_file_pages() relies on that: an entry of a file page without PTE_W can be dropped
// and faulted in again from the file.
static int fault_file(struct mm *mm, struct vma *v, vaddr_t va, bool write, int *code)
{
    // Pages that contain the end of a program's data are private copies with a zeroed tail.
    if (va + PAGE_SIZE > v->file_end) {
        paddr_t src = 0;
        paddr_t copy = 0;
        int err = vfs_get_pages(v->vn, (v->offset + (va - v->start)) / PAGE_SIZE, 1, &src);
        uint64_t *pte = err == 0 ? pte_walk(mm->root_pt, va, true) : NULL;
        copy = pte ? alloc_user_page() : 0;
        if (copy == 0) {
            if (src) {
                free_page(src);
            }
            return err == 0 || err == -ENOMEM ? FAULT_OOM : fail(code, SIGBUS, BUS_ADRERR);
        }
        memcpy((void *)(uintptr_t)copy, (const void *)(uintptr_t)src, v->file_end - va);
        free_page(src);
        set_pte(mm, pte, make_pte(copy, v->prot, true));
        return 0;
    }

    vaddr_t first = va;
    vaddr_t last = va + PAGE_SIZE;
    if (!write) {
        vaddr_t window = FAULT_AROUND * PAGE_SIZE;
        first = va & ~(window - 1);
        last = first + window;
        vaddr_t limit = v->file_end < v->end ? v->file_end & ~(PAGE_SIZE - 1) : v->end;
        first = first < v->start ? v->start : first;
        last = last > limit ? limit : last;
    }
    paddr_t pages[FAULT_AROUND] = {0};
    size_t count = (last - first) / PAGE_SIZE;
    int err = vfs_get_pages(v->vn, (v->offset + (first - v->start)) / PAGE_SIZE, count, pages);
    int ret = 0;
    if (pages[(va - first) / PAGE_SIZE] == 0) {
        // Beyond the end of the file, or unreadable
        ret = err == -ENOMEM ? FAULT_OOM : fail(code, SIGBUS, BUS_ADRERR);
    }
    bool wrote_exec = false;
    for (size_t i = 0; i < count; i++) {
        if (pages[i] == 0) {
            continue;
        }
        vaddr_t at = first + i * PAGE_SIZE;
        uint64_t *pte = ret == 0 ? pte_walk(mm->root_pt, at, true) : NULL;
        if (!pte || *pte != 0) {
            free_page(pages[i]);
            if (!pte && ret == 0) {
                ret = FAULT_OOM;
            }
            continue;
        }
        set_pte_nosync(mm, pte, make_pte(pages[i], v->prot, false), &wrote_exec);
    }
    if (wrote_exec && is_current(mm)) {
        smp_sync_instructions();
    }
    if (ret == 0 && !v->program) {
        vfs_note_mapped_read(v->vn);
    }
    return ret;
}

static int fault_anon_locked(struct mm *mm, struct vma *v, vaddr_t va, uint64_t *l1e, uint64_t *pte)
{
    uint64_t *l0 = (uint64_t *)(uintptr_t)pte_pa(*l1e);
    size_t start_idx = vpn(va, 0);
    vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
    bool allow_batch = pmm_free_pages_at_least(2 * USER_RESERVE_PAGES + ANON_FAULT_BATCH);

    if (allow_batch && (va == mm->last_anon_va + PAGE_SIZE ||
                        (start_idx > 0 && pte_is_resident(l0[start_idx - 1])))) {
        size_t block_end = (start_idx + ANON_FAULT_BATCH) & ~(ANON_FAULT_BATCH - 1);
        size_t vma_end_idx = (v->end < hbase + HUGE_PAGE_SIZE)
                                 ? (size_t)((v->end - hbase) / PAGE_SIZE)
                                 : HUGE_PAGE_PAGES;
        size_t limit = block_end < vma_end_idx ? block_end : vma_end_idx;
        size_t run_end = start_idx;
        while (run_end < limit && l0[run_end] == 0) {
            run_end++;
        }
        size_t count = run_end - start_idx;
        paddr_t pages[ANON_FAULT_BATCH];
        size_t got = alloc_user_pages_batch(pages, count);
        if (got == 0) {
            return FAULT_OOM;
        }
        bool is_exec = (v->prot & PROT_EXEC) != 0;
        if (is_exec) {
            for (size_t i = 0; i < got; i++) {
                arch_code_written(pages[i], PAGE_SIZE);
            }
        }
        arch_mb();
        for (size_t i = 0; i < got; i++) {
            l0[start_idx + i] = make_pte(pages[i], v->prot, true);
        }
        arch_mb();
        mm->resident_pages += got;
        mm->minflt++;
        if (mm->resident_pages > mm->peak_resident) {
            mm->peak_resident = mm->resident_pages;
        }
        if (is_exec && is_current(mm)) {
            smp_sync_instructions();
        }
        size_t end_idx = start_idx + got - 1;
        mm->last_anon_va = hbase + end_idx * PAGE_SIZE;
        if (got > 1) {
            __atomic_add_fetch(&stat_anon_batch_faults, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&stat_anon_batch_pages, got, __ATOMIC_RELAXED);
        }
        if (!v->shared && v->end != USER_STACK_TOP && v->hugepage == 0 &&
            hbase >= v->start && hbase + HUGE_PAGE_SIZE <= v->end &&
            ((end_idx & 63) == 63 || (start_idx >> 6) != (end_idx >> 6))) {
            (void)promote_huge_pte(mm, v, l1e);
        }
        return 0;
    }

    if (allow_batch && (va == mm->last_anon_va - PAGE_SIZE ||
                        (start_idx + 1 < HUGE_PAGE_PAGES && pte_is_resident(l0[start_idx + 1])))) {
        size_t block_start = start_idx & ~(ANON_STACK_BATCH - 1);
        size_t vma_start_idx = (v->start > hbase) ? (size_t)((v->start - hbase) / PAGE_SIZE) : 0UL;
        size_t floor_idx = block_start > vma_start_idx ? block_start : vma_start_idx;
        size_t run_start = start_idx;
        while (run_start > floor_idx && l0[run_start - 1] == 0) {
            run_start--;
        }
        size_t count = start_idx - run_start + 1;
        paddr_t pages[ANON_STACK_BATCH];
        size_t got = alloc_user_pages_batch(pages, count);
        if (got == 0) {
            return FAULT_OOM;
        }
        bool is_exec = (v->prot & PROT_EXEC) != 0;
        if (is_exec) {
            for (size_t i = 0; i < got; i++) {
                arch_code_written(pages[i], PAGE_SIZE);
            }
        }
        arch_mb();
        for (size_t i = 0; i < got; i++) {
            l0[start_idx - i] = make_pte(pages[i], v->prot, true);
        }
        arch_mb();
        mm->resident_pages += got;
        mm->minflt++;
        if (mm->resident_pages > mm->peak_resident) {
            mm->peak_resident = mm->resident_pages;
        }
        if (is_exec && is_current(mm)) {
            smp_sync_instructions();
        }
        mm->last_anon_va = hbase + (start_idx - (got - 1)) * PAGE_SIZE;
        if (got > 1) {
            __atomic_add_fetch(&stat_anon_batch_faults, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&stat_anon_batch_pages, got, __ATOMIC_RELAXED);
        }
        return 0;
    }

    paddr_t pa = alloc_user_page();
    if (pa == 0) {
        return FAULT_OOM;
    }
    set_pte(mm, pte, make_pte(pa, v->prot, true));
    mm->last_anon_va = va;
    if (!v->shared && v->end != USER_STACK_TOP && v->hugepage == 0 &&
        hbase >= v->start && hbase + HUGE_PAGE_SIZE <= v->end &&
        (start_idx & 63) == 63) {
        (void)promote_huge_pte(mm, v, l1e);
    }
    return 0;
}

static int fault_locked(struct mm *mm, vaddr_t va, int access, int *code)
{
    va &= ~(PAGE_SIZE - 1);
    struct vma *v = find_vma(mm, va);
    if (!v) {
        return fail(code, SIGSEGV, SEGV_MAPERR);
    }
    if (v->prot == PROT_NONE || (access & ~(v->prot | PROT_READ))) {
        return fail(code, SIGSEGV, SEGV_ACCERR);
    }
    bool write = (access & PROT_WRITE) != 0;
    uint64_t *l1e = pte_l1_walk(mm->root_pt, va, true);
    if (!l1e) {
        return FAULT_OOM;
    }

    vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
    if (*l1e == 0 && hbase >= v->start && hbase + HUGE_PAGE_SIZE <= v->end) {
        if (!v->vn && !v->shared && v->end != USER_STACK_TOP && v->hugepage > 0) {
            paddr_t hpa = alloc_user_huge_page();
            if (hpa != 0) {
                uint64_t val = make_huge_pte(hpa, v->prot, true);
                if (pte_flags(val) & PTE_X) {
                    arch_code_written(hpa, HUGE_PAGE_SIZE);
                }
                arch_mb();
                *l1e = val;
                arch_mb();
                mm->resident_pages += HUGE_PAGE_PAGES;
                mm->minflt++;
                mm->peak_resident = mm->resident_pages > mm->peak_resident ? mm->resident_pages : mm->peak_resident;
                __atomic_add_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&stat_huge_anon_faults, 1, __ATOMIC_RELAXED);
                if (is_current(mm) && (pte_flags(val) & PTE_X)) {
                    smp_sync_instructions();
                }
                return 0;
            }
        } else if (v->vn && v->vn->type == VNODE_CHARDEV && v->vn->ops->get_page && v->hugepage >= 0) {
            size_t base_pg = (v->offset + (hbase - v->start)) / PAGE_SIZE;
            paddr_t first_pa = 0;
            if (vfs_get_pages(v->vn, base_pg, 1, &first_pa) == 0 &&
                first_pa != 0 && is_aligned(first_pa, HUGE_PAGE_SIZE)) {
                size_t got = 1;
                bool contig = true;
                paddr_t batch[FAULT_AROUND];
                while (got < HUGE_PAGE_PAGES && contig) {
                    size_t want = HUGE_PAGE_PAGES - got;
                    if (want > FAULT_AROUND) {
                        want = FAULT_AROUND;
                    }
                    memset(batch, 0, sizeof(batch));
                    if (vfs_get_pages(v->vn, base_pg + got, want, batch) != 0) {
                        contig = false;
                        for (size_t i = 0; i < want; i++) {
                            if (batch[i] != 0) {
                                free_page(batch[i]);
                            }
                        }
                        break;
                    }
                    for (size_t i = 0; i < want; i++) {
                        if (batch[i] != first_pa + (got + i) * PAGE_SIZE) {
                            contig = false;
                        }
                    }
                    if (!contig) {
                        for (size_t i = 0; i < want; i++) {
                            if (batch[i] != 0) {
                                free_page(batch[i]);
                            }
                        }
                        break;
                    }
                    got += want;
                }
                if (contig && got == HUGE_PAGE_PAGES) {
                    bool writable = v->shared && (v->prot & PROT_WRITE);
                    arch_mb();
                    *l1e = make_huge_pte(first_pa, v->prot, writable);
                    arch_mb();
                    mm->resident_pages += HUGE_PAGE_PAGES;
                    mm->minflt++;
                    mm->peak_resident = mm->resident_pages > mm->peak_resident ? mm->resident_pages : mm->peak_resident;
                    __atomic_add_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
                    __atomic_add_fetch(&stat_huge_dev_faults, 1, __ATOMIC_RELAXED);
                    return 0;
                }
                free_pages(first_pa, got);
            } else if (first_pa != 0) {
                free_page(first_pa);
            }
        }
    }

    if (l1_is_huge(*l1e)) {
        if (pte_valid(*l1e) && !(pte_flags(*l1e) & PTE_A)) {
            uint64_t hf = pte_flags(*l1e) | PTE_A;
            *l1e = pte_make_huge(pte_pa(*l1e), hf);
            if (is_current(mm)) {
                vmm_asid_flush_local(mm->root_pt);
            }
            if (!(write && !(hf & PTE_W))) {
                return 0;
            }
        }
        if (write && !(pte_flags(*l1e) & PTE_W)) {
            paddr_t hpa = pte_pa(*l1e);
            if (v->shared || all_subpages_exclusive(hpa)) {
                *l1e = make_huge_pte(hpa, v->prot, true);
                flush_tlb(mm);
                return 0;
            }
            if (!split_huge_pte(mm, l1e, true)) {
                return FAULT_OOM;
            }
        } else {
            if (is_current(mm)) {
                vmm_asid_flush_local(mm->root_pt);
            }
            return 0;
        }
    }

    uint64_t *pte = pte_walk(mm->root_pt, va, true);
    if (!pte) {
        return FAULT_OOM;
    }
    if (*pte == 0) {
        if (v->vn) {
            int sig = fault_file(mm, v, va, write, code);
            if (sig != 0) {
                return sig;
            }
        } else {
            return fault_anon_locked(mm, v, va, l1e, pte);
        }
    }
    if (pte_is_swap(*pte)) {
        paddr_t pa = alloc_user_page();
        if (pa == 0) {
            return FAULT_OOM;
        }
        unsigned stype = pte_swap_type(*pte);
        uint32_t sslot = pte_swap_slot(*pte);
        int err = (stype == PTE_SWAP_TYPE_ZPOOL) ? swap_zpool_load(sslot, pa)
                                                 : swap_disk_load(sslot, pa);
        if (err != 0) {
            free_page(pa);
            return fail(code, SIGBUS, SI_KERNEL);
        }
        *pte = make_pte(pa, v->prot, (v->prot & PROT_WRITE) != 0);
        mm->resident_pages++;
        mm->minflt++;
        if (mm->resident_pages > mm->peak_resident) {
            mm->peak_resident = mm->resident_pages;
        }
        refault_record(&mm->recent, va, monotonic_ns(), __atomic_load_n(&refault_window_ns, __ATOMIC_RELAXED));
        __atomic_add_fetch(&stat_anon_refaults, 1, __ATOMIC_RELAXED);
        swap_put(stype, sslot);
        if (is_current(mm)) {
            vmm_asid_flush_local(mm->root_pt);
        }
        return 0;
    }
    if (pte_valid(*pte) && !(pte_flags(*pte) & PTE_A)) {
        uint64_t pf = pte_flags(*pte) | PTE_A;
        *pte = pte_make(pte_pa(*pte), pf);
        if (is_current(mm)) {
            vmm_asid_flush_local(mm->root_pt);
        }
        if (!(write && !(pf & PTE_W))) {
            return 0;
        }
    }
    if (write && !(pte_flags(*pte) & PTE_W)) {
        return make_writable(mm, v, va, pte, code);
    }
    if (is_current(mm)) {
        vmm_asid_flush_local(mm->root_pt); // Another thread may have resolved it
    }
    return 0;
}

static uint64_t stat_suspend_freed;
static size_t reclaim_anon_one_mm(struct mm *, size_t, bool, size_t, bool, bool, bool);

// Suspend the background programs (proc_pressure_suspend) and page out their anonymous memory, in
// use or not, since they will not run until memory is back: up to SUSPEND_PAGEOUT_MAX pages a
// call, and the next round of the fault takes more.
#define SUSPEND_PAGEOUT_MAX 8192UL
static size_t suspend_background(struct mm *faulting)
{
    struct mm *mms[16];
    int n = proc_pressure_suspend(faulting, mms, 16);
    size_t freed = 0;
    for (int i = 0; i < n; i++) {
        struct mm *m = mms[i];
        mutex_lock(&m->lock);
        if (freed < SUSPEND_PAGEOUT_MAX && __atomic_load_n(&m->users, __ATOMIC_ACQUIRE) > 1) {
            freed += reclaim_anon_one_mm(m, SUSPEND_PAGEOUT_MAX - freed, swap_disk_active(), 0, false, true, false);
        }
        mutex_unlock(&m->lock);
        mm_destroy(m);
    }
    __atomic_add_fetch(&stat_suspend_freed, freed, __ATOMIC_RELAXED);
    return freed;
}

int mm_fault(struct mm *mm, vaddr_t va, int access, int *code)
{
    // Rounds that free something do not count against the fault: with a swap area the committed
    // memory can be larger than RAM, and a program that allocates faster than reclaim should be
    // slowed down by paging, not killed. Rounds that free nothing end it (MM_FAULT_DRY_ROUNDS),
    // and MM_FAULT_MAX_ROUNDS bounds the whole fault.
    for (int round = 0, dry = 0; dry < MM_FAULT_DRY_ROUNDS && round < MM_FAULT_MAX_ROUNDS; round++) {
        // Reclaim before taking the lock: under it, this address space's own file mappings could
        // not be taken down, and a process that maps a large file would be killed for lack of room.
        for (int i = 0; i < 4 && !pmm_free_pages_at_least(2 * USER_RESERVE_PAGES + 256); i++) {
            if (vfs_shrink_page_cache(256) == 0) {
                break;
            }
        }
        mutex_lock(&mm->lock);
        int sig = fault_locked(mm, va, access, code);
        mutex_unlock(&mm->lock);
        if (sig != FAULT_OOM) {
            mm_mempressure_check();
            return sig;
        }
        size_t freed = vfs_shrink_page_cache(512);
        if (freed >= 16) {
            dry = 0;
            continue;
        }
        size_t anon_freed = mm_reclaim_anon(256, false);
        if (anon_freed >= 8) {
            dry = 0;
            continue;
        }
        // Then suspend background programs and page their memory out: compressed while the pool
        // has room, else to swap.
        if (suspend_background(mm) >= 8) {
            dry = 0;
            continue;
        }
        // Compression did not give enough back. A swap area is there to be used before anything
        // is killed, so write pages out to it (decision 3 of Phase 27: reclaim, compress, swap,
        // and only then choose a victim).
        if (swap_disk_active()) {
            anon_freed = mm_reclaim_anon(256, true);
            if (anon_freed >= 8) {
                dry = 0;
                continue;
            }
        }
        dry++;
        size_t free_before = pmm_free_pages();
        int vpid = 0;
        size_t vrss = 0;
        char vcomm[16] = {0};
        int res = proc_oom_kill(mm, &vpid, vcomm, &vrss);
        if (res > 0) {
            mm_mempressure_record_oom(vpid, vcomm, vrss);
        }
        if (res == 2) {
            // A different, larger process was killed; wait briefly for its pages to be freed.
            for (int w = 0; w < 30 && pmm_free_pages() < free_before + 256; w++) {
                spin_lock(&oom_wait_lock);
                (void)proc_sleep(&oom_wait_chan, &oom_wait_lock, monotonic_ns() + 10 * NSEC_PER_MSEC, false);
                spin_unlock(&oom_wait_lock);
            }
            dry = 0;
            continue;
        }
        *code = SI_KERNEL;
        return SIGKILL;
    }
    *code = SI_KERNEL;
    return SIGKILL;
}

bool mm_write(struct mm *mm, vaddr_t va, const void *buf, size_t len)
{
    const uint8_t *src = (const uint8_t *)buf;
    bool ok = true;
    mutex_lock(&mm->lock);
    while (len > 0 && ok) {
        int code;
        ok = fault_locked(mm, va, PROT_WRITE, &code) == 0;
        if (ok) {
            size_t off = va % PAGE_SIZE;
            size_t n = PAGE_SIZE - off < len ? PAGE_SIZE - off : len;
            paddr_t pa = 0;
            vmm_translate(mm->root_pt, va, &pa, NULL);
            memcpy((uint8_t *)(uintptr_t)pa, src, n);
            va += n;
            src += n;
            len -= n;
        }
    }
    mutex_unlock(&mm->lock);
    return ok;
}

// Read or write memory of another process, for ptrace and /proc/PID/mem. Writes go through to
// private mappings without write permission, such as code that gets a breakpoint, on a private
// copy of the page. Returns the bytes copied, or -EIO if there were none.
long mm_access(struct mm *mm, vaddr_t va, void *buf, size_t len, bool write)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    mutex_lock(&mm->lock);
    while (done < len) {
        struct vma *v = find_vma(mm, va);
        if (!v || v->prot == PROT_NONE || (write && v->shared && !(v->prot & PROT_WRITE))) {
            break;
        }
        bool force = write && !(v->prot & PROT_WRITE);
        int code;
        if (fault_locked(mm, va, write && !force ? PROT_WRITE : PROT_READ, &code) != 0) {
            break;
        }
        if (force) {
            uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
            if (l1e && l1_is_huge(*l1e) && !split_huge_pte(mm, l1e, true)) {
                break;
            }
        }
        paddr_t pa = 0;
        vmm_translate(mm->root_pt, va & ~(PAGE_SIZE - 1), &pa, NULL);
        if (force && page_refs(pa) > 1) {
            uint64_t *pte = pte_walk(mm->root_pt, va & ~(PAGE_SIZE - 1), false);
            paddr_t copy = alloc_user_page();
            if (copy == 0) {
                break;
            }
            memcpy((void *)(uintptr_t)copy, (const void *)(uintptr_t)pa, PAGE_SIZE);
            *pte = make_pte(copy, v->prot, false);
            flush_tlb(mm);
            free_page(pa);
            pa = copy;
        }
        size_t off = va % PAGE_SIZE;
        size_t n = PAGE_SIZE - off < len - done ? PAGE_SIZE - off : len - done;
        uint8_t *mem = (uint8_t *)(uintptr_t)pa + off;
        if (write) {
            memcpy(mem, p + done, n);
        } else {
            memcpy(p + done, mem, n);
        }
        if (write && (v->prot & PROT_EXEC)) {
            arch_code_written((paddr_t)(uintptr_t)mem, n);
            smp_sync_instructions();
        }
        va += n;
        done += n;
    }
    mutex_unlock(&mm->lock);
    return done > 0 ? (long)done : -EIO;
}

static void put_c(char *buf, size_t size, size_t *len, char c)
{
    if (*len < size) {
        buf[(*len)++] = c;
    }
}

static void put_s(char *buf, size_t size, size_t *len, const char *str)
{
    while (*str) {
        put_c(buf, size, len, *str++);
    }
}

// `v` in base `base`, at least `width` digits
static void put_u(char *buf, size_t size, size_t *len, uint64_t v, unsigned base, int width)
{
    char d[24];
    int n = 0;
    do {
        d[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    while (n < width) {
        d[n++] = '0';
    }
    while (n > 0) {
        put_c(buf, size, len, d[--n]);
    }
}

// Lines of /proc/PID/maps. `exe` names the mappings of the program.
size_t mm_maps(struct mm *mm, char *buf, size_t size, const char *exe)
{
    size_t len = 0;
    mutex_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next) {
        const char *name = v->vn && v->vn->path ? v->vn->path
                         : v->program && exe ? exe
                         : v->start == USER_SIGTRAMP_VA ? "[vdso]"
                         : v->end == USER_STACK_TOP ? "[stack]"
                         : !v->vn && mm->brk_base && v->start >= mm->brk_base && v->end <= USER_BRK_LIMIT ? "[heap]"
                                                                                                        : "";
        put_u(buf, size, &len, v->start, 16, 8);
        put_c(buf, size, &len, '-');
        put_u(buf, size, &len, v->end, 16, 8);
        put_c(buf, size, &len, ' ');
        put_c(buf, size, &len, v->prot & PROT_READ ? 'r' : '-');
        put_c(buf, size, &len, v->prot & PROT_WRITE ? 'w' : '-');
        put_c(buf, size, &len, v->prot & PROT_EXEC ? 'x' : '-');
        put_c(buf, size, &len, v->shared ? 's' : 'p');
        put_c(buf, size, &len, ' ');
        put_u(buf, size, &len, v->vn ? v->offset : 0, 16, 8);
        put_c(buf, size, &len, ' ');
        put_u(buf, size, &len, v->vn ? (v->vn->dev >> 8) & 0xff : 0, 16, 2);
        put_c(buf, size, &len, ':');
        put_u(buf, size, &len, v->vn ? v->vn->dev & 0xff : 0, 16, 2);
        put_c(buf, size, &len, ' ');
        put_u(buf, size, &len, v->vn ? v->vn->ino : 0, 10, 1);
        if (name[0]) {
            put_s(buf, size, &len, "                          ");
            put_s(buf, size, &len, name);
        }
        put_c(buf, size, &len, '\n');
    }
    mutex_unlock(&mm->lock);
    return len;
}

// Futexes in shared mappings are identified by physical address, so that processes agree on
// them. Private ones use the virtual address, because copy-on-write may move the page.
bool mm_futex_key(struct mm *mm, vaddr_t va, uint64_t *key)
{
    int code;
    mutex_lock(&mm->lock);
    bool ok = (va & 3) == 0 && fault_locked(mm, va, PROT_READ, &code) == 0;
    if (ok) {
        const struct vma *v = find_vma(mm, va);
        paddr_t pa = 0;
        vmm_translate(mm->root_pt, va, &pa, NULL);
        *key = v->shared ? pa
                         : 1UL << 63 | (uint64_t)(mm->id & 0x1ffffffU) << 38 | va;
    }
    mutex_unlock(&mm->lock);
    return ok;
}

// ===== Address spaces =====

struct mm *mm_create(void)
{
    if (sigtramp_page == 0) {
        sigtramp_page = alloc_page();
        arch_sigtramp_code((void *)(uintptr_t)sigtramp_page);
    }
    paddr_t root = vmm_create_user_table();
    if (root == 0) {
        return NULL;
    }
    struct mm *mm = (struct mm *)kzalloc(sizeof(struct mm));
    spin_init(&mm->lock.lk, "mm");
    mm->root_pt = root;
    mm->users = 1;
    mm->mmap_base = USER_MMAP_BASE;
    mm->rlim_data_cur = mm->rlim_data_max = ~0UL;
    mm->rlim_as_cur = mm->rlim_as_max = ~0UL;
    mm->id = __atomic_add_fetch(&next_mm_id, 1, __ATOMIC_RELAXED);

    struct vma *v = (struct vma *)kzalloc(sizeof(*v));
    v->start = USER_SIGTRAMP_VA;
    v->end = USER_SIGTRAMP_VA + PAGE_SIZE;
    v->prot = PROT_READ | PROT_EXEC;
    insert_vma(mm, v);
    uint64_t *pte = pte_walk(root, v->start, true);
    if (!pte) {
        mm_destroy(mm);
        return NULL;
    }
    page_get(sigtramp_page);
    set_pte(mm, pte, make_pte(sigtramp_page, v->prot, false));
    spin_lock(&all_mms_lock);
    mm->list_next = all_mms;
    if (all_mms) {
        all_mms->list_prev = mm;
    }
    all_mms = mm;
    spin_unlock(&all_mms_lock);
    return mm;
}

static void free_tables(paddr_t table, int level)
{
    uint64_t *pt = (uint64_t *)(uintptr_t)table;
    for (size_t i = 0; i < 512; i++) {
        if (pt[i] == 0) {
            continue;
        }
        if (level == 1 && l1_is_huge(pt[i])) {
            __atomic_sub_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
            free_pages(pte_pa(pt[i]), HUGE_PAGE_PAGES);
        } else if (level > 0) {
            free_tables(pte_pa(pt[i]), level - 1);
        } else if (pte_is_swap(pt[i])) {
            swap_put(pte_swap_type(pt[i]), pte_swap_slot(pt[i]));
        } else {
            free_page(pte_pa(pt[i]));
        }
    }
    free_page(table);
}

void mm_get(struct mm *mm)
{
    __atomic_add_fetch(&mm->users, 1, __ATOMIC_RELAXED);
}

// Drop a reference. The last one frees the address space, which must not be active on any hart.
void mm_destroy(struct mm *mm)
{
    if (__atomic_sub_fetch(&mm->users, 1, __ATOMIC_ACQ_REL) > 0) {
        return;
    }
    spin_lock(&all_mms_lock);
    if (mm->list_prev) {
        mm->list_prev->list_next = mm->list_next;
    } else if (all_mms == mm) {
        all_mms = mm->list_next;
    }
    if (mm->list_next) {
        mm->list_next->list_prev = mm->list_prev;
    }
    spin_unlock(&all_mms_lock);
    mutex_lock(&mm->lock); // A reclaimer that found it on the list is done once this returns
    mutex_unlock(&mm->lock);
    uint64_t *l2 = (uint64_t *)(uintptr_t)mm->root_pt;
    for (size_t i = 0; i < 512; i++) {
        if (l2[i] != 0 && !vmm_is_kernel_slot(i)) {
            free_tables(pte_pa(l2[i]), 1);
        }
    }
    vmm_asid_free(mm->root_pt);
    free_page(mm->root_pt);
    while (mm->vmas) {
        struct vma *v = mm->vmas;
        mm->vmas = v->next;
        if (v->shared && v->vn) {
            vfs_sync_pages(v->vn);
        }
        free_vma(v);
    }
    kfree(mm);
}

struct mm *mm_fork(struct mm *parent)
{
    struct mm *child = mm_create();
    if (!child) {
        return NULL;
    }
    bool ok = true;
    mutex_lock(&child->lock); // Listed already: reclaim must not look at it half copied
    mutex_lock(&parent->lock);
    child->brk_base = parent->brk_base;
    child->mmap_base = parent->mmap_base;
    child->brk_cur = parent->brk_cur;
    child->rlim_data_cur = parent->rlim_data_cur;
    child->rlim_data_max = parent->rlim_data_max;
    child->rlim_as_cur = parent->rlim_as_cur;
    child->rlim_as_max = parent->rlim_as_max;
    for (struct vma *v = parent->vmas; v && ok; v = v->next) {
        if (v->start == USER_SIGTRAMP_VA) {
            continue;
        }
        if (v->committed && !commit(vma_pages(v))) {
            ok = false;
            break;
        }
        struct vma *cv = copy_vma(v);
        cv->locked = false; // Memory locks are not inherited
        insert_vma(child, cv);
        vaddr_t va = v->start;
        while (va < v->end && ok) {
            vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
            vaddr_t hend = hbase + HUGE_PAGE_SIZE;
            uint64_t *src_l1e = pte_l1_walk(parent->root_pt, va, false);
            if (!src_l1e || *src_l1e == 0) {
                va = hend;
                continue;
            }
            if (l1_is_huge(*src_l1e)) {
                if (va == hbase && hend <= v->end) {
                    uint64_t *dst_l1e = pte_l1_walk(child->root_pt, hbase, true);
                    if (!dst_l1e) {
                        ok = false;
                        break;
                    }
                    paddr_t hpa = pte_pa(*src_l1e);
                    if (!v->shared) {
                        *src_l1e = pte_make_huge(hpa, pte_flags(*src_l1e) & ~(PTE_W | PTE_D));
                    }
                    for (size_t i = 0; i < HUGE_PAGE_PAGES; i++) {
                        page_get(hpa + i * PAGE_SIZE);
                    }
                    *dst_l1e = *src_l1e;
                    child->resident_pages += HUGE_PAGE_PAGES;
                    __atomic_add_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
                    va = hend;
                    continue;
                }
                if (!split_huge_pte(parent, src_l1e, true)) {
                    ok = false;
                    break;
                }
            }
            uint64_t *src_l0 = (uint64_t *)(uintptr_t)pte_pa(*src_l1e);
            vaddr_t chunk_end = hend < v->end ? hend : v->end;
            for (; va < chunk_end; va += PAGE_SIZE) {
                uint64_t *pte = &src_l0[vpn(va, 0)];
                if (*pte == 0) {
                    continue;
                }
                uint64_t *to = pte_walk(child->root_pt, va, true);
                if (!to) {
                    ok = false;
                    break;
                }
                if (pte_is_swap(*pte)) {
                    swap_get(pte_swap_type(*pte), pte_swap_slot(*pte));
                    *to = *pte;
                    continue;
                }
                if (!v->shared) {
                    *pte = pte_make(pte_pa(*pte), pte_flags(*pte) & ~(PTE_W | PTE_D));
                }
                page_get(pte_pa(*pte));
                *to = *pte;
                child->resident_pages++;
            }
        }
    }
    flush_tlb(parent);
    mutex_unlock(&parent->lock);
    mutex_unlock(&child->lock);
    if (!ok) {
        mm_destroy(child);
        return NULL;
    }
    return child;
}

// ===== Reclaiming mapped file pages =====

// Next address space after id `after` (in id order) whose lock could be taken, locked; NULL when
// none is left. Address spaces whose lock is busy are passed over: the caller may hold its own,
// or locks a holder waits for.
static struct mm *next_unlocked_mm(uint32_t *after)
{
    for (;;) {
        struct mm *best = NULL;
        spin_lock(&all_mms_lock);
        for (struct mm *m = all_mms; m; m = m->list_next) {
            if (m->id > *after && (!best || m->id < best->id)) {
                best = m;
            }
        }
        if (!best) {
            spin_unlock(&all_mms_lock);
            return NULL;
        }
        *after = best->id;
        bool locked = __atomic_load_n(&best->users, __ATOMIC_ACQUIRE) > 0 && mutex_trylock(&best->lock);
        spin_unlock(&all_mms_lock);
        if (locked) {
            return best;
        }
    }
}

// Next address space after id `after` (in id order), locked, waiting for the lock rather than
// passing a busy one over; NULL when none is left. Only for the last attempt before a process is
// killed: a process that allocates without pause is in a fault most of the time, so its pages can
// be paged out only by waiting for one fault to end. The caller must hold no address-space lock,
// and must drop the reference with mm_destroy() after unlocking.
static struct mm *next_mm_waiting(uint32_t *after)
{
    for (;;) {
        struct mm *best = NULL;
        spin_lock(&all_mms_lock);
        for (struct mm *m = all_mms; m; m = m->list_next) {
            if (m->id > *after && (!best || m->id < best->id)) {
                best = m;
            }
        }
        if (!best) {
            spin_unlock(&all_mms_lock);
            return NULL;
        }
        *after = best->id;
        bool live = __atomic_load_n(&best->users, __ATOMIC_ACQUIRE) > 0;
        if (live) {
            mm_get(best);
        }
        spin_unlock(&all_mms_lock);
        if (!live) {
            continue;
        }
        mutex_lock(&best->lock);
        if (__atomic_load_n(&best->users, __ATOMIC_ACQUIRE) > 1) {
            return best;
        }
        // Its process left while this one waited: nothing to take, and the reference is the last.
        mutex_unlock(&best->lock);
        mm_destroy(best);
    }
}

static void drop_unmapped(struct mm *mm, paddr_t *batch, size_t *n, size_t *done)
{
    if (*n == 0) {
        return;
    }
    flush_tlb(mm); // No hart may still reach a page whose reference goes
    free_pages_batch(batch, *n);
    *done += *n;
    *n = 0;
}

size_t mm_unmap_file_pages(struct vnode *vn, size_t max)
{
    size_t done = 0;
    uint32_t after = 0;
    struct mm *mm;
    while (done < max && (mm = next_unlocked_mm(&after)) != NULL) {
        paddr_t batch[64];
        size_t n = 0;
        for (struct vma *v = mm->vmas; v && done + n < max; v = v->next) {
            if (v->vn != vn || v->locked) {
                continue;
            }
            vaddr_t va = v->start;
            vaddr_t end = v->file_end < v->end ? v->file_end & ~(PAGE_SIZE - 1) : v->end;
            while (va < end && done + n < max) {
                vaddr_t hend = (va & ~(HUGE_PAGE_SIZE - 1)) + HUGE_PAGE_SIZE;
                uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
                if (!l1e || *l1e == 0 || l1_is_huge(*l1e)) {
                    va = hend;
                    continue;
                }
                uint64_t *l0 = (uint64_t *)(uintptr_t)pte_pa(*l1e);
                vaddr_t chunk_end = hend < end ? hend : end;
                for (; va < chunk_end && done + n < max; va += PAGE_SIZE) {
                    uint64_t e = l0[vpn(va, 0)];
                    // A private copy (written, or a program's last data page) is not the file's.
                    if (!pte_valid(e) || (pte_flags(e) & PTE_W) ||
                        !vfs_cache_page_clean_locked(vn, (v->offset + (va - v->start)) / PAGE_SIZE, pte_pa(e))) {
                        continue;
                    }
                    l0[vpn(va, 0)] = 0;
                    mm->resident_pages--;
                    batch[n++] = pte_pa(e);
                    if (n == sizeof(batch) / sizeof(batch[0])) {
                        drop_unmapped(mm, batch, &n, &done);
                    }
                }
            }
        }
        drop_unmapped(mm, batch, &n, &done);
        mutex_unlock(&mm->lock);
    }
    __atomic_add_fetch(&stat_reclaim_unmapped, done, __ATOMIC_RELAXED);
    return done;
}

paddr_t mm_root(const struct mm *mm)
{
    return mm->root_pt;
}

void mm_usage(const struct mm *mm, size_t *mapped, size_t *resident)
{
    *mapped = mm->mapped_pages;
    *resident = mm->resident_pages;
}

void mm_fault_stats(const struct mm *mm, uint64_t *minflt, uint64_t *peak_pages)
{
    *minflt = mm ? mm->minflt : 0;
    *peak_pages = mm ? (mm->peak_resident > mm->resident_pages ? mm->peak_resident : mm->resident_pages) : 0;
}

void mm_set_mmap_base(struct mm *mm, vaddr_t base)
{
    mm->mmap_base = base;
}

int mm_rlimit(struct mm *mm, int resource, const uint64_t *new_lim, uint64_t *old_lim, bool privileged)
{
    mutex_lock(&mm->lock);
    uint64_t *cur = resource == 2 ? &mm->rlim_data_cur : &mm->rlim_as_cur;
    uint64_t *max = resource == 2 ? &mm->rlim_data_max : &mm->rlim_as_max;
    if (old_lim) {
        old_lim[0] = *cur;
        old_lim[1] = *max;
    }
    int err = 0;
    if (new_lim) {
        if (new_lim[0] > new_lim[1]) {
            err = -EINVAL;
        } else if (new_lim[1] > *max && !privileged) {
            err = -EPERM;
        } else {
            *cur = new_lim[0];
            *max = new_lim[1];
        }
    }
    mutex_unlock(&mm->lock);
    return err;
}

static bool page_range(vaddr_t addr, size_t *len);
static bool covered(struct mm *mm, vaddr_t from, vaddr_t to);

// Pages in locked regions
static size_t locked_pages(const struct mm *mm)
{
    size_t n = 0;
    for (const struct vma *v = mm->vmas; v; v = v->next) {
        if (v->locked) {
            n += vma_pages(v);
        }
    }
    return n;
}

// Whether `extra` more locked pages stay within RLIMIT_MEMLOCK. Root is not limited.
static bool memlock_ok(const struct mm *mm, size_t extra)
{
    struct proc_group *g = proc_current()->group;
    uint64_t lim = g->rlim[RLIMIT_MEMLOCK][0];
    if (g->euid == 0 || lim == PROC_RLIM_INFINITY) {
        return true;
    }
    return locked_pages(mm) + extra <= lim / PAGE_SIZE;
}

// Fault in the pages of locked regions in [from, to) while memory is plentiful. A page that
// cannot be brought in now is faulted in on first access and then stays.
static void populate_locked(struct mm *mm, vaddr_t from, vaddr_t to)
{
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (!v->locked || v->end <= from || v->start >= to || !(v->prot & PROT_READ)) {
            continue;
        }
        vaddr_t va = v->start > from ? v->start : from;
        vaddr_t end = v->end < to ? v->end : to;
        for (; va < end; va += PAGE_SIZE) {
            if (!pmm_free_pages_at_least(2 * USER_RESERVE_PAGES + 256)) {
                return;
            }
            uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
            if (l1e && l1_is_huge(*l1e)) {
                continue;
            }
            uint64_t *pte = l1e && *l1e ? pte_walk(mm->root_pt, va, false) : NULL;
            if (pte && pte_valid(*pte)) {
                continue;
            }
            int code = 0;
            (void)fault_locked(mm, va, PROT_READ, &code);
        }
    }
}

long mm_mlock(struct mm *mm, vaddr_t addr, size_t len, bool lock)
{
    vaddr_t start = addr & ~(PAGE_SIZE - 1);
    len += addr - start;
    if (!page_range(start, &len)) {
        return -ENOMEM;
    }
    mutex_lock(&mm->lock);
    long ret = 0;
    vaddr_t end = start + len;
    if (!covered(mm, start, end)) {
        ret = -ENOMEM;
    } else if (lock) {
        struct proc_group *g = proc_current()->group;
        size_t extra = 0;
        for (struct vma *v = mm->vmas; v; v = v->next) {
            if (!v->locked && v->start < end && start < v->end) {
                vaddr_t s = v->start > start ? v->start : start;
                vaddr_t e = v->end < end ? v->end : end;
                extra += (e - s) / PAGE_SIZE;
            }
        }
        if (g->euid != 0 && g->rlim[RLIMIT_MEMLOCK][0] == 0) {
            ret = -EPERM;
        } else if (!memlock_ok(mm, extra)) {
            ret = -ENOMEM;
        }
    }
    if (ret == 0 && len) {
        split_at(mm, start);
        split_at(mm, end);
        for (struct vma *v = mm->vmas; v; v = v->next) {
            if (v->start >= start && v->end <= end) {
                v->locked = lock;
            }
        }
        if (lock) {
            populate_locked(mm, start, end);
        }
    }
    mutex_unlock(&mm->lock);
    return ret;
}

long mm_mlockall(struct mm *mm, int flags)
{
    if (!(flags & (MCL_CURRENT | MCL_FUTURE)) || (flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT))) {
        return -EINVAL;
    }
    struct proc_group *g = proc_current()->group;
    if (g->euid != 0 && g->rlim[RLIMIT_MEMLOCK][0] == 0) {
        return -EPERM;
    }
    mutex_lock(&mm->lock);
    long ret = 0;
    if (flags & MCL_CURRENT) {
        size_t extra = 0;
        for (struct vma *v = mm->vmas; v; v = v->next) {
            if (!v->locked && v->start != USER_SIGTRAMP_VA) {
                extra += vma_pages(v);
            }
        }
        if (!memlock_ok(mm, extra)) {
            ret = -ENOMEM;
        } else {
            for (struct vma *v = mm->vmas; v; v = v->next) {
                if (v->start != USER_SIGTRAMP_VA) {
                    v->locked = true;
                }
            }
            if (!(flags & MCL_ONFAULT)) {
                populate_locked(mm, 0, USER_STACK_TOP + PAGE_SIZE);
            }
        }
    }
    if (ret == 0) {
        mm->lock_future = (flags & MCL_FUTURE) != 0;
    }
    mutex_unlock(&mm->lock);
    return ret;
}

long mm_munlockall(struct mm *mm)
{
    mutex_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next) {
        v->locked = false;
    }
    mm->lock_future = false;
    mutex_unlock(&mm->lock);
    return 0;
}

static bool as_limit_ok(const struct mm *mm, size_t extra_pages)
{
    if (mm->rlim_as_cur == ~0UL) {
        return true;
    }
    return (mm->mapped_pages + extra_pages) <= mm->rlim_as_cur / PAGE_SIZE;
}

// Free space of `len` bytes in the mmap region, or 0
vaddr_t mm_find_gap(struct mm *mm, size_t len)
{
    mutex_lock(&mm->lock);
    vaddr_t at = find_gap(mm, len);
    mutex_unlock(&mm->lock);
    return at;
}

void mm_set_brk(struct mm *mm, vaddr_t base)
{
    mm->brk_base = mm->brk_cur = base;
}

static int map_locked(struct mm *mm, const struct vma *tmpl)
{
    struct vma *v = (struct vma *)kmalloc(sizeof(*v));
    *v = *tmpl;
    // Writable private memory must be backed by RAM eventually. Stacks are exempt because
    // hardly any program uses more than a fraction of one.
    v->committed = (v->prot & PROT_WRITE) && !v->shared && v->end != USER_STACK_TOP;
    if (v->committed && !commit(vma_pages(v))) {
        kfree(v);
        return -ENOMEM;
    }
    if (v->vn) {
        vnode_get(v->vn);
        if (v->program) {
            __atomic_fetch_add(&v->vn->running, 1, __ATOMIC_RELAXED);
        }
    }
    count_writer(v, 1);
    v->locked = mm->lock_future;
    insert_vma(mm, v);
    return 0;
}

int mm_map_program(struct mm *mm, vaddr_t start, vaddr_t end, int prot, struct vnode *vn,
                   uint64_t offset, vaddr_t file_end)
{
    if (!user_range_ok(start, end - start)) {
        return -ENOEXEC;
    }
    struct vma v = {
        .start = start, .end = end, .prot = prot, .may_write = true, .program = vn != NULL,
        .vn = vn, .offset = offset, .file_end = file_end,
    };
    mutex_lock(&mm->lock); // Reclaim may be looking at the regions
    int ret = is_free(mm, start, end) ? map_locked(mm, &v) : -ENOEXEC;
    mutex_unlock(&mm->lock);
    return ret;
}

long mm_mmap(struct mm *mm, vaddr_t addr, size_t len, int prot, int flags, struct file *f, int64_t offset)
{
    int type = flags & (MAP_SHARED | MAP_PRIVATE);
    if (len == 0 || offset % (int64_t)PAGE_SIZE != 0 || (type != MAP_SHARED && type != MAP_PRIVATE)) {
        return -EINVAL;
    }
    if (f && ((uint64_t)offset + len < (uint64_t)offset || (uint64_t)offset + len < len)) {
        return -EOVERFLOW;
    }
    if (offset < 0) {
        return -EINVAL;
    }
    if (len > USER_STACK_TOP) {
        return -ENOMEM;
    }
    len = align_up(len, PAGE_SIZE);
    struct vma v = {.prot = prot, .shared = type != MAP_PRIVATE, .may_write = true, .offset = (uint64_t)offset};

    struct vnode *anon = NULL;
    if (f && f->vnode->type == VNODE_CHARDEV && f->vnode->rdev == DEV_ZERO_RDEV) {
        f = NULL; // Mapping /dev/zero is the traditional way to get anonymous memory
    }
    if (f) {
        int acc = f->flags & O_ACCMODE;
        // Devices whose memory can be mapped (/dev/fb0) hand out their pages with get_page().
        bool mappable = f->vnode->type == VNODE_FILE ? f->vnode->ops->read != NULL
                        : f->vnode->type == VNODE_CHARDEV && f->vnode->ops->get_page;
        if (!mappable) {
            return -ENODEV;
        }
        if (acc == O_WRONLY || (f->flags & O_PATH) || (v.shared && (prot & PROT_WRITE) && acc != O_RDWR)) {
            return -EACCES;
        }
        v.may_write = !v.shared || acc == O_RDWR;
        if (v.shared && (f->vnode->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) {
            if (prot & PROT_WRITE) {
                return -EPERM;
            }
            v.may_write = false; // Nor may mprotect() make it writable later
        }
        v.vn = f->vnode;
    } else {
        v.offset = 0;
        if (v.shared) {
            if (len / PAGE_SIZE > pmm_free_pages()) {
                return -ENOMEM;
            }
            v.vn = anon = tmpfs_create_anonymous(len);
        }
    }

    mutex_lock(&mm->lock);
    long ret;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        ret = addr % PAGE_SIZE != 0 || !user_range_ok(addr, len) ? -EINVAL : (long)addr;
        if (ret > 0 && (flags & MAP_FIXED_NOREPLACE) && !is_free(mm, addr, addr + len)) {
            ret = -EEXIST;
        }
        if (ret > 0) {
            unmap_locked(mm, addr, addr + len);
        }
    } else {
        addr = align_up(addr, PAGE_SIZE);
        if (!user_range_ok(addr, len) || !is_free(mm, addr, addr + len)) {
            addr = find_gap(mm, len);
        }
        ret = addr ? (long)addr : -ENOMEM;
    }
    if (ret > 0) {
        if (!as_limit_ok(mm, len / PAGE_SIZE)) {
            ret = -ENOMEM;
        } else if (mm->map_count >= MAX_MAP_COUNT) {
            ret = -ENOMEM; // Too many regions
        } else if (mm->lock_future && !memlock_ok(mm, len / PAGE_SIZE)) {
            ret = -EAGAIN; // mlockall(MCL_FUTURE) could not lock the new mapping
        } else {
            v.start = (vaddr_t)ret;
            v.end = v.start + len;
            v.file_end = v.end;
            int err = map_locked(mm, &v);
            ret = err != 0 ? err : ret;
            if (ret > 0 && (flags & MAP_POPULATE) && (prot & (PROT_READ | PROT_WRITE))) {
                struct vma *pv = find_vma(mm, (vaddr_t)ret);
                if (pv && !pv->vn && !pv->shared) {
                    vaddr_t va = pv->start;
                    while (va < pv->end && pmm_free_pages_at_least(2 * USER_RESERVE_PAGES + ANON_FAULT_BATCH)) {
                        uint64_t *l1e = pte_l1_walk(mm->root_pt, va, true);
                        if (!l1e) {
                            break;
                        }
                        vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
                        if (*l1e == 0 && va == hbase && hbase + HUGE_PAGE_SIZE <= pv->end &&
                            pv->hugepage >= 0 &&
                            pmm_free_pages_at_least(2 * USER_RESERVE_PAGES + HUGE_PAGE_PAGES)) {
                            paddr_t hpa = alloc_user_huge_page();
                            if (hpa != 0) {
                                uint64_t val = make_huge_pte(hpa, pv->prot, true);
                                if (pte_flags(val) & PTE_X) {
                                    arch_code_written(hpa, HUGE_PAGE_SIZE);
                                }
                                arch_mb();
                                *l1e = val;
                                arch_mb();
                                mm->resident_pages += HUGE_PAGE_PAGES;
                                if (mm->resident_pages > mm->peak_resident) {
                                    mm->peak_resident = mm->resident_pages;
                                }
                                __atomic_add_fetch(&stat_huge_active, 1, __ATOMIC_RELAXED);
                                __atomic_add_fetch(&stat_huge_anon_faults, 1, __ATOMIC_RELAXED);
                                if (is_current(mm) && (pte_flags(val) & PTE_X)) {
                                    smp_sync_instructions();
                                }
                                va += HUGE_PAGE_SIZE;
                                continue;
                            }
                        }
                        if (l1_is_huge(*l1e)) {
                            va = hbase + HUGE_PAGE_SIZE;
                            continue;
                        }
                        uint64_t *l0 = (uint64_t *)(uintptr_t)pte_pa(*l1e);
                        size_t idx = vpn(va, 0);
                        vaddr_t chunk_end = hbase + HUGE_PAGE_SIZE;
                        if (chunk_end > pv->end) {
                            chunk_end = pv->end;
                        }
                        size_t end_idx = (size_t)((chunk_end - hbase) / PAGE_SIZE);
                        while (idx < end_idx && pmm_free_pages_at_least(2 * USER_RESERVE_PAGES + ANON_FAULT_BATCH)) {
                            if (l0[idx] != 0) {
                                idx++;
                                continue;
                            }
                            size_t run = 0;
                            while (idx + run < end_idx && run < ANON_FAULT_BATCH && l0[idx + run] == 0) {
                                run++;
                            }
                            paddr_t pages[ANON_FAULT_BATCH];
                            size_t got = alloc_user_pages_batch(pages, run);
                            if (got == 0) {
                                idx = end_idx;
                                va = pv->end;
                                break;
                            }
                            bool is_exec = (pv->prot & PROT_EXEC) != 0;
                            if (is_exec) {
                                for (size_t i = 0; i < got; i++) {
                                    arch_code_written(pages[i], PAGE_SIZE);
                                }
                            }
                            arch_mb();
                            for (size_t i = 0; i < got; i++) {
                                l0[idx + i] = make_pte(pages[i], pv->prot, true);
                            }
                            arch_mb();
                            mm->resident_pages += got;
                            if (mm->resident_pages > mm->peak_resident) {
                                mm->peak_resident = mm->resident_pages;
                            }
                            if (is_exec && is_current(mm)) {
                                smp_sync_instructions();
                            }
                            if (got > 1) {
                                __atomic_add_fetch(&stat_anon_batch_faults, 1, __ATOMIC_RELAXED);
                                __atomic_add_fetch(&stat_anon_batch_pages, got, __ATOMIC_RELAXED);
                            }
                            idx += got;
                        }
                        if (va < pv->end) {
                            va = chunk_end;
                        }
                    }
                } else if (pv && pv->vn && pv->vn->type == VNODE_FILE) {
                    int dummy_code = 0;
                    for (vaddr_t va = pv->start; va < pv->end; va += FAULT_AROUND * PAGE_SIZE) {
                        if (fault_file(mm, pv, va, false, &dummy_code) != 0) {
                            break;
                        }
                    }
                }
            }
        }
    }
    mutex_unlock(&mm->lock);
    vnode_put(anon);
    return ret;
}

static bool page_range(vaddr_t addr, size_t *len)
{
    if (addr % PAGE_SIZE != 0 || *len > USER_STACK_TOP) {
        return false;
    }
    *len = align_up(*len, PAGE_SIZE);
    return *len == 0 || (addr + *len > addr && addr + *len <= USER_STACK_TOP + PAGE_SIZE);
}

long mm_munmap(struct mm *mm, vaddr_t addr, size_t len)
{
    if (len == 0 || !page_range(addr, &len)) {
        return -EINVAL;
    }
    mutex_lock(&mm->lock);
    unmap_locked(mm, addr, addr + len);
    mutex_unlock(&mm->lock);
    return 0;
}

// Check that a range is completely mapped.
static bool covered(struct mm *mm, vaddr_t from, vaddr_t to)
{
    while (from < to) {
        const struct vma *v = find_vma(mm, from);
        if (!v) {
            return false;
        }
        from = v->end;
    }
    return true;
}

long mm_mprotect(struct mm *mm, vaddr_t addr, size_t len, int prot)
{
    if (!page_range(addr, &len) || (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))) {
        return -EINVAL;
    }
    vaddr_t end = addr + len;
    long ret = 0;
    mutex_lock(&mm->lock);
    if (!covered(mm, addr, end)) {
        ret = -ENOMEM;
    } else if (len > 0) {
        split_at(mm, addr);
        split_at(mm, end);
    }
    for (struct vma *v = mm->vmas; v && ret == 0; v = v->next) {
        if (v->start < addr || v->end > end) {
            continue;
        }
        if ((prot & PROT_WRITE) && !v->may_write) {
            ret = -EACCES;
            break;
        }
        if ((prot & PROT_WRITE) && !v->shared && !v->committed && v->end != USER_STACK_TOP) {
            if (!commit(vma_pages(v))) {
                ret = -ENOMEM;
                break;
            }
            v->committed = true;
        }
        v->prot = prot;
        vaddr_t va = v->start;
        while (va < v->end && ret == 0) {
            vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
            vaddr_t hend = hbase + HUGE_PAGE_SIZE;
            uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
            if (!l1e || *l1e == 0) {
                va = hend;
                continue;
            }
            if (l1_is_huge(*l1e)) {
                if (va == hbase && hend <= v->end) {
                    paddr_t hpa = pte_pa(*l1e);
                    bool writable = v->shared ? (pte_flags(*l1e) & PTE_W) != 0 : all_subpages_exclusive(hpa);
                    *l1e = make_huge_pte(hpa, prot, writable);
                    va = hend;
                    continue;
                }
                if (!split_huge_pte(mm, l1e, true)) {
                    ret = -ENOMEM;
                    break;
                }
            }
            uint64_t *l0 = (uint64_t *)(uintptr_t)pte_pa(*l1e);
            vaddr_t chunk_end = hend < v->end ? hend : v->end;
            for (; va < chunk_end; va += PAGE_SIZE) {
                uint64_t *pte = &l0[vpn(va, 0)];
                if (*pte == 0 || pte_is_swap(*pte)) {
                    continue;
                }
                paddr_t pa = pte_pa(*pte);
                // Keep write access only where no copy or dirty marking is needed; other pages
                // regain it through a fault.
                bool writable = v->shared ? (pte_flags(*pte) & PTE_W) != 0 : page_refs(pa) == 1;
                *pte = make_pte(pa, prot, writable);
            }
        }
    }
    flush_tlb(mm);
    if (prot & PROT_EXEC) {
        smp_sync_instructions();
    }
    mutex_unlock(&mm->lock);
    return ret;
}

vaddr_t mm_brk(struct mm *mm, vaddr_t new_brk)
{
    mutex_lock(&mm->lock);
    vaddr_t old_end = align_up(mm->brk_cur, PAGE_SIZE);
    vaddr_t new_end = align_up(new_brk, PAGE_SIZE);
    if (new_brk >= mm->brk_base && new_end <= USER_BRK_LIMIT) {
        bool ok = true;
        if (new_end < old_end) {
            unmap_locked(mm, new_end, old_end);
        } else if (new_end > old_end) {
            struct vma *heap = old_end > mm->brk_base ? find_vma(mm, old_end - 1) : NULL;
            size_t pages = (new_end - old_end) / PAGE_SIZE;
            ok = (new_end - mm->brk_base) <= mm->rlim_data_cur &&
                 as_limit_ok(mm, pages) && is_free(mm, old_end, new_end);
            if (ok && heap && !heap->vn && heap->committed && heap->prot == (PROT_READ | PROT_WRITE)) {
                ok = commit(pages);
                if (ok) {
                    heap->end = new_end;
                    mm->mapped_pages += pages;
                }
            } else if (ok) {
                struct vma v = {.start = old_end, .end = new_end, .prot = PROT_READ | PROT_WRITE, .may_write = true};
                ok = map_locked(mm, &v) == 0;
            }
        }
        if (ok) {
            mm->brk_cur = new_brk;
        }
    }
    vaddr_t ret = mm->brk_cur;
    mutex_unlock(&mm->lock);
    return ret;
}

long mm_mremap(struct mm *mm, vaddr_t addr, size_t old_len, size_t new_len, int flags)
{
    if (!page_range(addr, &old_len) || new_len == 0 || new_len > USER_STACK_TOP || (flags & ~1)) {
        return -EINVAL; // Only MREMAP_MAYMOVE
    }
    new_len = align_up(new_len, PAGE_SIZE);
    long ret = (long)addr;
    mutex_lock(&mm->lock);
    struct vma *v = find_vma(mm, addr);
    if (!v || old_len == 0 || addr + old_len > v->end) {
        ret = -EFAULT;
    } else if (new_len < old_len) {
        unmap_locked(mm, addr + new_len, addr + old_len);
    } else if (new_len > old_len) {
        size_t extra = new_len - old_len;
        split_at(mm, addr);
        split_at(mm, addr + old_len);
        v = find_vma(mm, addr);
        bool in_place = user_range_ok(addr, new_len) && is_free(mm, addr + old_len, addr + new_len);
        vaddr_t to = in_place ? addr : (flags & 1) ? find_gap(mm, new_len) : 0;
        if (to == 0 || !as_limit_ok(mm, extra / PAGE_SIZE) || (v->committed && !commit(extra / PAGE_SIZE))) {
            ret = -ENOMEM;
        } else {
            bool whole_file = v->file_end == v->end;
            if (!in_place) {
                for (vaddr_t va = v->start & ~(HUGE_PAGE_SIZE - 1); va < v->end; va += HUGE_PAGE_SIZE) {
                    uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
                    if (l1e && l1_is_huge(*l1e) && !split_huge_pte(mm, l1e, true)) {
                        ret = -ENOMEM;
                        break;
                    }
                }
            }
            if (!in_place && ret > 0) {
                FOR_EACH_PTE(mm, va, pte, v->start, v->end) {
                    uint64_t *dst = pte_walk(mm->root_pt, to + (va - addr), true);
                    if (!dst) {
                        ret = -ENOMEM;
                        break;
                    }
                    *dst = *pte;
                }
            }
            if (ret < 0) { // Forget the copied entries; the originals still own the pages
                for (vaddr_t va = to; va < to + old_len; va += PAGE_SIZE) {
                    uint64_t *dst = pte_walk(mm->root_pt, va, false);
                    if (dst) {
                        *dst = 0;
                    }
                }
                if (v->committed) {
                    uncommit(extra / PAGE_SIZE);
                }
            } else {
                if (!in_place) {
                    FOR_EACH_PTE(mm, va, pte, v->start, v->end) {
                        *pte = 0;
                    }
                    flush_tlb(mm);
                    struct vma **pp = &mm->vmas;
                    while (*pp != v) {
                        pp = &(*pp)->next;
                    }
                    *pp = v->next;
                    mm->mapped_pages -= vma_pages(v);
                    mm->map_count--;
                    v->start = to;
                    v->end = to + new_len;
                    insert_vma(mm, v);
                } else {
                    v->end += extra;
                    mm->mapped_pages += extra / PAGE_SIZE;
                }
                if (whole_file) {
                    v->file_end = v->end;
                }
                ret = (long)to;
            }
        }
    }
    mutex_unlock(&mm->lock);
    return ret;
}

long mm_msync(struct mm *mm, vaddr_t addr, size_t len, int flags)
{
    if (!page_range(addr, &len) || (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) ||
        (flags & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC)) {
        return -EINVAL;
    }
    mutex_lock(&mm->lock);
    long ret = covered(mm, addr, addr + len) ? 0 : -ENOMEM;
    for (struct vma *v = mm->vmas; v && ret == 0 && (flags & MS_INVALIDATE); v = v->next) {
        if (v->locked && v->start < addr + len && addr < v->end) {
            ret = -EBUSY; // Locked pages cannot be invalidated
        }
    }
    for (struct vma *v = mm->vmas; v && ret == 0; v = v->next) {
        if (v->shared && v->vn && v->start < addr + len && addr < v->end) {
            vfs_sync_pages(v->vn);
        }
    }
    mutex_unlock(&mm->lock);
    return ret;
}

long mm_madvise(struct mm *mm, vaddr_t addr, size_t len, int advice)
{
    enum { MADV_DONTNEED = 4, MADV_FREE = 8, MADV_HUGEPAGE = 14, MADV_NOHUGEPAGE = 15 };
    if (!page_range(addr, &len)) {
        return -EINVAL;
    }
    if (advice != MADV_DONTNEED && advice != MADV_FREE &&
        advice != MADV_HUGEPAGE && advice != MADV_NOHUGEPAGE) {
        return 0; // Hints that need no action
    }
    mutex_lock(&mm->lock);
    long ret = covered(mm, addr, addr + len) ? 0 : -ENOMEM;
    if (ret == 0 && (advice == MADV_HUGEPAGE || advice == MADV_NOHUGEPAGE)) {
        if (len > 0) {
            split_at(mm, addr);
            split_at(mm, addr + len);
            int8_t mode = advice == MADV_HUGEPAGE ? 1 : -1;
            for (struct vma *v = mm->vmas; v; v = v->next) {
                if (v->start >= addr && v->end <= addr + len) {
                    v->hugepage = mode;
                }
            }
        }
    } else {
        for (struct vma *v = mm->vmas; v && ret == 0; v = v->next) {
            vaddr_t from = v->start > addr ? v->start : addr;
            vaddr_t to = v->end < addr + len ? v->end : addr + len;
            if (from < to) {
                zap_range(mm, from, to);
            }
        }
    }
    mutex_unlock(&mm->lock);
    return ret;
}

size_t mm_user_reserve_pages(void)
{
    return USER_RESERVE_PAGES;
}

size_t mm_mem_available_pages(void)
{
    size_t total = pmm_total_pages();
    size_t free = pmm_free_pages();
    size_t usable = free > USER_RESERVE_PAGES ? free - USER_RESERVE_PAGES : 0;
    size_t avail = usable + vfs_page_cache_reclaimable();
    return avail < total ? avail : total;
}

int mm_mempressure_level(void)
{
    size_t total = pmm_total_pages();
    size_t free = pmm_free_pages();
    // Decide the acute case before counting the reclaimable page cache: mm_mempressure_check()
    // asks on every fault while free memory is this low.
    if (free < 2 * USER_RESERVE_PAGES) {
        return 2;
    }
    size_t avail = mm_mem_available_pages();
    if (avail <= total / 32) {
        return 2;
    }
    if (avail <= total / 8) {
        return 1;
    }
    return 0;
}

static size_t reclaim_anon_one_mm(struct mm *, size_t, bool, size_t, bool, bool, bool);

void mm_mempressure_check(void)
{
    size_t free = pmm_free_pages();
    size_t total = pmm_total_pages();
    if (free > total / 8 && free >= 4 * USER_RESERVE_PAGES) {
        if (__atomic_load_n(&mempressure_level, __ATOMIC_RELAXED) != 0) {
            __atomic_store_n(&mempressure_level, 0, __ATOMIC_RELEASE);
        }
        return;
    }
    static uint32_t check_tick;
    if (free >= 2 * USER_RESERVE_PAGES && (__atomic_fetch_add(&check_tick, 1, __ATOMIC_RELAXED) & 255U) != 0) {
        return;
    }
    uint32_t lvl = (uint32_t)mm_mempressure_level();
    // Age a small window ahead of acute pressure. Only the faulting
    // address space, no waiting on a busy lock, at most once per 256 faults.
    struct process *cur = proc_current();
    if (lvl == 1 && free >= 2 * USER_RESERVE_PAGES && cur && cur->group && cur->group->mm) {
        struct mm *mm = cur->group->mm;
        if (mutex_trylock(&mm->lock)) {
            reclaim_anon_one_mm(mm, 1, false, 64, true, false, false);
            mutex_unlock(&mm->lock);
        }
    }
    uint32_t prev = __atomic_load_n(&mempressure_level, __ATOMIC_RELAXED);
    if (lvl != prev) {
        __atomic_store_n(&mempressure_level, lvl, __ATOMIC_RELEASE);
        if (lvl > prev) {
            __atomic_fetch_add(&mempressure_events, 1, __ATOMIC_RELAXED);
            proc_wakeup_io(&mempressure_chan);
        }
    }
}

void mm_mempressure_record_oom(int pid, const char *comm, size_t rss_pages)
{
    __atomic_fetch_add(&stat_oom_kills, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&mempressure_events, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&mempressure_level, 2, __ATOMIC_RELEASE);
    __atomic_store_n(&last_oom_pid, pid, __ATOMIC_RELAXED);
    __atomic_store_n(&last_oom_rss_pages, rss_pages, __ATOMIC_RELAXED);
    if (comm) {
        for (int i = 0; i < 15; i++) {
            last_oom_comm[i] = comm[i];
            if (!comm[i]) {
                break;
            }
        }
        last_oom_comm[15] = '\0';
    }
    proc_wakeup_io(&mempressure_chan);
}

short mm_mempressure_poll(short events)
{
    poll_register(&mempressure_chan);
    if (mm_mempressure_level() >= 1) {
        return (short)(events & (POLLIN | POLLPRI));
    }
    return 0;
}

size_t mm_mempressure_status(char *buf, size_t cap)
{
    int lvl = mm_mempressure_level();
    const char *lname = lvl == 2 ? "critical" : lvl == 1 ? "low" : "none";
    size_t len = 0;
    put_s(buf, cap, &len, "level=");
    put_s(buf, cap, &len, lname);
    put_s(buf, cap, &len, "\nlevel_num=");
    put_u(buf, cap, &len, (uint64_t)lvl, 10, 1);
    put_s(buf, cap, &len, "\navail_kb=");
    put_u(buf, cap, &len, mm_mem_available_pages() * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nfree_kb=");
    put_u(buf, cap, &len, pmm_free_pages() * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nreclaimable_kb=");
    put_u(buf, cap, &len, vfs_page_cache_reclaimable() * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\ntotal_kb=");
    put_u(buf, cap, &len, pmm_total_pages() * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nshmem_kb=");
    put_u(buf, cap, &len, tmpfs_used_pages() * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nevents=");
    put_u(buf, cap, &len, __atomic_load_n(&mempressure_events, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\noom_kills=");
    put_u(buf, cap, &len, __atomic_load_n(&stat_oom_kills, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nlast_victim_pid=");
    put_u(buf, cap, &len, (uint64_t)__atomic_load_n(&last_oom_pid, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nlast_victim_rss_kb=");
    put_u(buf, cap, &len, __atomic_load_n(&last_oom_rss_pages, __ATOMIC_RELAXED) * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nlast_victim_comm=");
    put_s(buf, cap, &len, last_oom_comm[0] ? last_oom_comm : "-");
    uint64_t sus_now, sus, thaws;
    proc_pressure_stats(&sus_now, &sus, &thaws);
    put_s(buf, cap, &len, "\nsuspended=");
    put_u(buf, cap, &len, sus_now, 10, 1);
    put_s(buf, cap, &len, "\nsuspends=");
    put_u(buf, cap, &len, sus, 10, 1);
    put_s(buf, cap, &len, "\nresumes=");
    put_u(buf, cap, &len, thaws, 10, 1);
    put_s(buf, cap, &len, "\nsuspend_paged_out_kb=");
    put_u(buf, cap, &len, __atomic_load_n(&stat_suspend_freed, __ATOMIC_RELAXED) * (PAGE_SIZE / 1024), 10, 1);
    put_c(buf, cap, &len, '\n');
    return len;
}

size_t mm_proc_status(char *buf, size_t cap)
{
    size_t len = 0;
    put_s(buf, cap, &len, "kernel_huge_pages ");
    put_u(buf, cap, &len, vmm_kernel_huge_pages(), 10, 1);
    put_s(buf, cap, &len, "\nuser_huge_active ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_huge_active, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nuser_huge_anon_faults ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_huge_anon_faults, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nuser_huge_dev_faults ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_huge_dev_faults, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nuser_huge_splits ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_huge_splits, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nreclaim_unmapped ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_reclaim_unmapped, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nanon_refaults ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_refaults, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nanon_skipped ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_skipped, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nanon_fallbacks ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_fallbacks, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nrefault_window_ms ");
    put_u(buf, cap, &len, __atomic_load_n(&refault_window_ns, __ATOMIC_RELAXED) / 1000000ULL, 10, 1);
    put_s(buf, cap, &len, "\nanon_scanned ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_scanned, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nanon_aged ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_aged, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nanon_freed ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_freed, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nreclaim_ns ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_reclaim_ns, __ATOMIC_RELAXED), 10, 1);
    struct swap_stats ss;
    swap_get_stats(&ss);
    put_s(buf, cap, &len, "\nzpool_stored_pages ");
    put_u(buf, cap, &len, ss.zpool_stored_pages, 10, 1);
    put_s(buf, cap, &len, "\nzpool_backing_kb ");
    put_u(buf, cap, &len, ss.zpool_backing_pages * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nzpool_dir_kb ");
    put_u(buf, cap, &len, ss.zpool_dir_pages * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nzpool_zero_stores ");
    put_u(buf, cap, &len, ss.zpool_zero_stores, 10, 1);
    put_s(buf, cap, &len, "\nzpool_zero_loads ");
    put_u(buf, cap, &len, ss.zpool_zero_loads, 10, 1);
    put_s(buf, cap, &len, "\nzpool_compresses ");
    put_u(buf, cap, &len, ss.zpool_compresses, 10, 1);
    put_s(buf, cap, &len, "\nzpool_decompresses ");
    put_u(buf, cap, &len, ss.zpool_decompresses, 10, 1);
    put_s(buf, cap, &len, "\nzpool_rejected ");
    put_u(buf, cap, &len, ss.zpool_rejected, 10, 1);
    put_s(buf, cap, &len, "\nswap_total_kb ");
    put_u(buf, cap, &len, ss.disk_total_pages * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nswap_used_kb ");
    put_u(buf, cap, &len, ss.disk_used_pages * (PAGE_SIZE / 1024), 10, 1);
    put_s(buf, cap, &len, "\nswap_outs ");
    put_u(buf, cap, &len, ss.disk_swapouts, 10, 1);
    put_s(buf, cap, &len, "\nswap_ins ");
    put_u(buf, cap, &len, ss.disk_swapins, 10, 1);
    struct pmm_pcp_stats ps;
    pmm_get_pcp_stats(&ps);
    put_s(buf, cap, &len, "\npcp_alloc_hits ");
    put_u(buf, cap, &len, ps.alloc_hits, 10, 1);
    put_s(buf, cap, &len, "\npcp_alloc_misses ");
    put_u(buf, cap, &len, ps.alloc_misses, 10, 1);
    put_s(buf, cap, &len, "\npcp_free_hits ");
    put_u(buf, cap, &len, ps.free_hits, 10, 1);
    put_s(buf, cap, &len, "\npcp_drains ");
    put_u(buf, cap, &len, ps.drains, 10, 1);
    put_s(buf, cap, &len, "\npcp_cached_pages ");
    put_u(buf, cap, &len, ps.cached_pages, 10, 1);
    put_s(buf, cap, &len, "\nanon_batch_faults ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_batch_faults, __ATOMIC_RELAXED), 10, 1);
    put_s(buf, cap, &len, "\nanon_batch_pages ");
    put_u(buf, cap, &len, __atomic_load_n(&stat_anon_batch_pages, __ATOMIC_RELAXED), 10, 1);
    put_c(buf, cap, &len, '\n');
    return len;
}

// Limit page-table probes separately from successful evictions. A hot or
// sparse mapping should not consume an entire fault's latency budget. The
// pressure sampler only ages entries, never writes to the swap device.
static size_t reclaim_anon_one_mm(struct mm *mm, size_t max, bool prefer_disk,
                                  size_t budget, bool age_only, bool take_young, bool no_disk)
{
    paddr_t batch[64];
    size_t n = 0;
    size_t done = 0;
    size_t failed = 0;
    bool need_flush = false;
    size_t scanned = 0, aged = 0;
    // Keep the aging hand independent of the eviction hand. Only short
    // probes honour hints. A full sweep can always reclaim a restored page.
    vaddr_t cursor = age_only ? mm->age_cursor : (budget ? mm->reclaim_cursor : 0);
    bool protect = budget && !prefer_disk && !age_only;
    uint64_t now = protect ? monotonic_ns() : 0;
    size_t skipped = 0;
    const size_t extension = budget < 512 ? budget : 512;
    vaddr_t resume = 0;

    for (struct vma *v = mm->vmas; v && done + n < max && failed < max; v = v->next) {
        if (v->vn || v->shared || v->prot == PROT_NONE || v->start == USER_SIGTRAMP_VA || v->locked) {
            continue;
        }
        if (v->end <= cursor) continue;
        vaddr_t va = cursor > v->start ? cursor : v->start;
        while (va < v->end && done + n < max && failed < max) {
            if (budget && scanned >= budget) {
                resume = va;
                goto finish;
            }
            vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
            vaddr_t hend = hbase + HUGE_PAGE_SIZE;
            uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
            if (!l1e || *l1e == 0) {
                scanned++;
                va = hend;
                continue;
            }
            if (l1_is_huge(*l1e)) {
                scanned++;
                if (!pte_valid(*l1e)) {
                    va = hend;
                    continue;
                }
                uint64_t hf = pte_flags(*l1e);
                if (hf & PTE_A) {
                    aged++;
                    *l1e = pte_make_huge(pte_pa(*l1e), hf & ~PTE_A);
                    need_flush = true;
                    va = hend;
                    continue;
                }
                if (age_only) { va = hend; continue; }
                if (!split_huge_pte(mm, l1e, true)) {
                    va = hend;
                    continue;
                }
            }
            uint64_t *l0 = (uint64_t *)(uintptr_t)pte_pa(*l1e);
            vaddr_t chunk_end = hend < v->end ? hend : v->end;
            for (; va < chunk_end && done + n < max && failed < max; va += PAGE_SIZE) {
                if (budget && scanned >= budget) {
                    resume = va;
                    goto finish;
                }
                scanned++;
                uint64_t *pte = &l0[vpn(va, 0)];
                if (!pte_valid(*pte)) {
                    continue;
                }
                paddr_t pa = pte_pa(*pte);
                if (page_refs(pa) != 1) {
                    continue;
                }
                if (protect && refault_recent(&mm->recent, va, now)) {
                    // Look a little farther for cold alternatives, with
                    // a hard cap even for a streaming swap-in workload.
                    if (skipped < extension) budget++;
                    skipped++;
                    continue;
                }
                uint64_t pf = pte_flags(*pte);
                if (pf & PTE_A) {
                    aged++;
                    *pte = pte_make(pa, pf & ~PTE_A);
                    need_flush = true;
                    // A page in use is only aged, so that the next sweep can take it. The last
                    // attempt before a process is killed takes it now: two sweeps of a large
                    // address space are slower than a program that keeps allocating, and paging
                    // a page that is in use out to swap beats killing its process.
                    if (!(prefer_disk || take_young) || age_only) {
                        continue;
                    }
                }
                if (age_only) continue;
                unsigned stype = 0;
                uint32_t sslot = 0;
                int err = -ENOSPC;
                if (prefer_disk && swap_disk_active()) {
                    err = swap_disk_store(pa, &sslot);
                    stype = PTE_SWAP_TYPE_DISK;
                } else {
                    err = swap_zpool_store(pa, &sslot);
                    stype = PTE_SWAP_TYPE_ZPOOL;
                    if (err != 0 && !no_disk && swap_disk_active()) {
                        err = swap_disk_store(pa, &sslot);
                        stype = PTE_SWAP_TYPE_DISK;
                    }
                }
                if (err != 0) {
                    failed++;
                    continue;
                }
                *pte = pte_make_swap(stype, sslot);
                mm->resident_pages--;
                need_flush = true;
                batch[n++] = pa;
                if (done + n == max) resume = va + PAGE_SIZE;
                if (n == 64) {
                    drop_unmapped(mm, batch, &n, &done);
                    need_flush = false;
                }
            }
        }
    }
finish:
    if (age_only) mm->age_cursor = resume;
    else if (budget) mm->reclaim_cursor = resume;
    if (skipped) __atomic_add_fetch(&stat_anon_skipped, skipped, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_anon_scanned, scanned, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_anon_aged, aged, __ATOMIC_RELAXED);
    if (n > 0) {
        drop_unmapped(mm, batch, &n, &done);
    } else if (need_flush) {
        flush_tlb(mm);
    }
    return done;
}

static size_t reclaim_anon(size_t goal_pages, bool prefer_disk, bool no_disk)
{
    uint64_t start = monotonic_ns();
    size_t freed = 0;
    // Probe a short window across address spaces before revisiting young
    // pages. Keep two full sweeps as a fallback for sparse or shared VMAs.
    for (int pass = 0; pass < 4 && freed < goal_pages; pass++) {
        if (pass == 2) __atomic_add_fetch(&stat_anon_fallbacks, 1, __ATOMIC_RELAXED);
        uint32_t after = 0;
        struct mm *mm;
        while (freed < goal_pages && (mm = next_unlocked_mm(&after)) != NULL) {
            size_t want = goal_pages - freed;
            size_t budget = pass < 2 ? (want < 256 ? 512 : want * 2) : 0;
            vaddr_t start_va = mm->reclaim_cursor;
            size_t n = reclaim_anon_one_mm(mm, want, prefer_disk, budget, false, false, no_disk);
            if (!pass && !n) mm->reclaim_cursor = start_va;
            freed += n;
            mutex_unlock(&mm->lock);
        }
    }
    // The passes above pass a busy address space over, so the one address space that holds nearly
    // all of the memory can stay out of reach while it faults. Before anything is killed, wait for
    // it: paging a page out beats killing the process it belongs to.
    if (prefer_disk && freed < goal_pages) {
        uint32_t after = 0;
        struct mm *mm;
        while (freed < goal_pages && (mm = next_mm_waiting(&after)) != NULL) {
            freed += reclaim_anon_one_mm(mm, goal_pages - freed, true, 0, false, false, false);
            mutex_unlock(&mm->lock);
            mm_destroy(mm);
        }
    }
    __atomic_add_fetch(&stat_anon_freed, freed, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_reclaim_ns, monotonic_ns() - start, __ATOMIC_RELAXED);
    return freed;
}

size_t mm_reclaim_anon(size_t goal_pages, bool prefer_disk)
{
    return reclaim_anon(goal_pages, prefer_disk, false);
}

size_t mm_compress_anon(size_t goal_pages)
{
    return reclaim_anon(goal_pages, false, true);
}

int mm_swapoff_disk(void)
{
    uint32_t after = 0;
    struct mm *mm;
    while ((mm = next_unlocked_mm(&after)) != NULL) {
        bool flushed = false;
        int err = 0;
        for (struct vma *v = mm->vmas; v && err == 0; v = v->next) {
            if (v->vn || v->shared) {
                continue;
            }
            vaddr_t va = v->start;
            while (va < v->end && err == 0) {
                vaddr_t hbase = va & ~(HUGE_PAGE_SIZE - 1);
                vaddr_t hend = hbase + HUGE_PAGE_SIZE;
                uint64_t *l1e = pte_l1_walk(mm->root_pt, va, false);
                if (!l1e || *l1e == 0 || l1_is_huge(*l1e)) {
                    va = hend;
                    continue;
                }
                uint64_t *l0 = (uint64_t *)(uintptr_t)pte_pa(*l1e);
                vaddr_t chunk_end = hend < v->end ? hend : v->end;
                for (; va < chunk_end; va += PAGE_SIZE) {
                    uint64_t *pte = &l0[vpn(va, 0)];
                    if (!pte_is_swap(*pte) || pte_swap_type(*pte) != PTE_SWAP_TYPE_DISK) {
                        continue;
                    }
                    paddr_t pa = alloc_user_page();
                    if (pa == 0) {
                        err = -ENOMEM;
                        break;
                    }
                    uint32_t slot = pte_swap_slot(*pte);
                    int lerr = swap_disk_load(slot, pa);
                    if (lerr != 0) {
                        free_page(pa);
                        err = lerr;
                        break;
                    }
                    *pte = make_pte(pa, v->prot, (v->prot & PROT_WRITE) != 0);
                    mm->resident_pages++;
                    if (mm->resident_pages > mm->peak_resident) {
                        mm->peak_resident = mm->resident_pages;
                    }
                    swap_put(PTE_SWAP_TYPE_DISK, slot);
                    flushed = true;
                }
            }
        }
        if (flushed) {
            flush_tlb(mm);
        }
        mutex_unlock(&mm->lock);
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

static bool cmd_prefix(const char *s, const char *p)
{
    while (*p) {
        if (*s++ != *p++) {
            return false;
        }
    }
    return true;
}

ssize_t mm_proc_control(const char *buf, size_t len)
{
    char cmd[64];
    size_t n = len < sizeof(cmd) - 1 ? len : sizeof(cmd) - 1;
    memcpy(cmd, buf, n);
    while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) {
        n--;
    }
    cmd[n] = '\0';

    if (cmd_prefix(cmd, "refault_window_ms ")) {
        const char *p = cmd + 18;
        uint64_t ms = 0;
        while (*p == ' ') {
            p++;
        }
        if (*p < '0' || *p > '9') {
            return -EINVAL;
        }
        while (*p >= '0' && *p <= '9' && ms <= REFAULT_WINDOW_MAX_MS) {
            ms = ms * 10 + (uint64_t)(*p++ - '0');
        }
        if (*p != '\0' || ms > REFAULT_WINDOW_MAX_MS) {
            return -EINVAL;
        }
        __atomic_store_n(&refault_window_ns, ms * 1000000ULL, __ATOMIC_RELAXED);
        return (ssize_t)len;
    }
    bool prefer_disk = false;
    const char *num = NULL;
    if (cmd_prefix(cmd, "reclaim_disk ")) {
        prefer_disk = true;
        num = cmd + 13;
    } else if (cmd_prefix(cmd, "reclaim ")) {
        num = cmd + 8;
    } else {
        return -EINVAL;
    }
    size_t goal = 0;
    while (*num == ' ') {
        num++;
    }
    while (*num >= '0' && *num <= '9') {
        goal = goal * 10 + (size_t)(*num++ - '0');
    }
    if (goal == 0) {
        return -EINVAL;
    }
    if (goal > 16384) {
        goal = 16384;
    }
    (void)mm_reclaim_anon(goal, prefer_disk);
    return (ssize_t)len;
}

// ===== Pages carried by port messages =====

// Take the pages of [va, va + len) for a message: the range must be private anonymous memory.
// Each page is faulted in, made read-only (so that whichever side writes first copies it), and
// referenced into `pages`. With `unmap` the range is then unmapped from this address space.
int mm_take_pages(struct mm *mm, vaddr_t va, size_t len, paddr_t *pages, bool unmap)
{
    if (len == 0 || va % PAGE_SIZE != 0 || len % PAGE_SIZE != 0 || !user_range_ok(va, len)) {
        return -EINVAL;
    }
    size_t n = len / PAGE_SIZE, got = 0;
    int err = 0;
    mutex_lock(&mm->lock);
    for (; got < n; got++) {
        vaddr_t a = va + got * PAGE_SIZE;
        struct vma *v = find_vma(mm, a);
        if (!v || v->vn || v->shared || !(v->prot & PROT_READ) || v->start == USER_SIGTRAMP_VA) {
            err = -EINVAL;
            break;
        }
        uint64_t *pte = NULL;
        for (int tries = 0; tries < 2 && !pte; tries++) {
            uint64_t *l1e = pte_l1_walk(mm->root_pt, a, false);
            if (l1e && l1_is_huge(*l1e) && !split_huge_pte(mm, l1e, true)) {
                break;
            }
            pte = pte_walk(mm->root_pt, a, false);
            if (!pte || *pte == 0 || pte_is_swap(*pte)) {
                pte = NULL;
                int code = 0;
                if (tries == 1 || fault_locked(mm, a, PROT_READ, &code) != 0) {
                    break;
                }
            }
        }
        if (!pte) {
            err = -ENOMEM;
            break;
        }
        paddr_t pa = pte_pa(*pte);
        if (pte_flags(*pte) & PTE_W) {
            *pte = pte_make(pa, pte_flags(*pte) & ~(PTE_W | PTE_D));
        }
        page_get(pa);
        pages[got] = pa;
    }
    flush_tlb(mm);
    if (err == 0 && unmap) {
        unmap_locked(mm, va, va + len);
    }
    mutex_unlock(&mm->lock);
    if (err != 0) {
        while (got > 0) {
            free_page(pages[--got]);
        }
    }
    return err;
}

// Map `n` pages taken by mm_take_pages() at a free address, private and read-write, copy-on-write
// while another holder shares them. The references in `pages` pass to the mapping, or are dropped
// on failure.
int mm_give_pages(struct mm *mm, const paddr_t *pages, size_t n, vaddr_t *out)
{
    int err = 0;
    size_t mapped = 0;
    mutex_lock(&mm->lock);
    vaddr_t va = as_limit_ok(mm, n) ? find_gap(mm, n * PAGE_SIZE) : 0;
    if (va == 0) {
        err = -ENOMEM;
    } else {
        struct vma t = {.start = va, .end = va + n * PAGE_SIZE, .prot = PROT_READ | PROT_WRITE, .may_write = true};
        t.file_end = t.end;
        err = map_locked(mm, &t);
    }
    for (; err == 0 && mapped < n; mapped++) {
        uint64_t *pte = pte_walk(mm->root_pt, va + mapped * PAGE_SIZE, true);
        if (!pte) {
            unmap_locked(mm, va, va + n * PAGE_SIZE); // Drops the pages mapped so far
            err = -ENOMEM;
            break;
        }
        set_pte(mm, pte, make_pte(pages[mapped], PROT_READ | PROT_WRITE, false));
        mm->resident_pages++;
    }
    if (mm->resident_pages > mm->peak_resident) {
        mm->peak_resident = mm->resident_pages;
    }
    mutex_unlock(&mm->lock);
    if (err != 0) {
        for (size_t i = mapped; i < n; i++) {
            free_page(pages[i]);
        }
        return err;
    }
    *out = va;
    return 0;
}
