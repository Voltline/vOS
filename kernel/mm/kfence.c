// FILE: kernel/mm/kfence.c
// KFENCE: sampled guarded heap allocations in a dedicated 39-bit kernel VA slot.
// Compiled without instrumentation so it cannot recurse into itself or UBSAN/SSP.

#include "kernel.h"
#include "kfence.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"

#ifdef CONFIG_KFENCE

#define KFENCE_NUM_OBJECTS       256UL
#define KFENCE_SAMPLE_INTERVAL_NS (10UL * 1000000UL) // 10 ms (100 Hz max)
#define KFENCE_POOL_PAGES        (2UL * KFENCE_NUM_OBJECTS + 1UL)
#define KFENCE_POOL_SIZE         (KFENCE_POOL_PAGES * PAGE_SIZE)

enum kfence_state {
    KFENCE_STATE_FREE = 0,
    KFENCE_STATE_ALLOCATED,
    KFENCE_STATE_FREED,
};

struct kfence_meta {
    paddr_t pa;
    vaddr_t addr;
    size_t size;
    uintptr_t alloc_pc;
    uintptr_t free_pc;
    int alloc_pid;
    int free_pid;
    enum kfence_state state;
    bool right_align;
};

static struct kfence_meta kfence_slots[KFENCE_NUM_OBJECTS];
static struct spinlock kfence_lock = SPINLOCK_INIT("kfence");
static bool kfence_ready = false;
static paddr_t kfence_scratch_pa = 0;

static uint64_t next_sample_ns = 0;
static uint64_t alloc_seq = 0;
static size_t next_slot = 0;

static struct kfence_stats stats;

// Test hooks (used only by /proc/vos/sanitizers).
static volatile bool test_expect_fault = false;
static volatile int test_caught_bug = KFENCE_BUG_NONE;
static volatile bool test_soft_free = false;

static inline uint8_t kfence_canary_byte(vaddr_t va)
{
    return (uint8_t)(0xa5U ^ (((uint32_t)va * 37U) & 0xffU));
}

static inline vaddr_t slot_page_va(size_t idx)
{
    return KFENCE_POOL_BASE + (2UL * idx + 1UL) * PAGE_SIZE;
}

static int current_pid_safe(void)
{
    const struct process *p = proc_current();
    return p ? p->pid : 0;
}

static const char *bug_name(int bug)
{
    switch (bug) {
    case KFENCE_BUG_OOB: return "out-of-bounds";
    case KFENCE_BUG_UAF: return "use-after-free";
    case KFENCE_BUG_DOUBLE_FREE: return "double-free";
    case KFENCE_BUG_CANARY: return "canary-corruption";
    default: return "invalid-access";
    }
}

void kfence_init(void)
{
    memset(kfence_slots, 0, sizeof(kfence_slots));
    memset(&stats, 0, sizeof(stats));
    stats.enabled = true;

    kfence_scratch_pa = alloc_page();
    for (size_t i = 0; i < KFENCE_NUM_OBJECTS; i++) {
        kfence_slots[i].pa = alloc_page();
        kfence_slots[i].state = KFENCE_STATE_FREE;
    }

    // Pre-populate L2/L1/L0 page tables for the entire KFENCE pool so later map/unmap
    // calls under kfence_lock never allocate page tables, and all user root page tables
    // share the populated L2 slot automatically.
    paddr_t kroot = vmm_kernel_root();
    for (size_t off = 0; off < KFENCE_POOL_SIZE; off += 512UL * PAGE_SIZE) {
        vmm_map_page(kroot, KFENCE_POOL_BASE + off, kfence_scratch_pa, PTE_R | PTE_W | PTE_G);
        vmm_unmap_page(kroot, KFENCE_POOL_BASE + off);
    }
    vaddr_t last_page = KFENCE_POOL_BASE + KFENCE_POOL_SIZE - PAGE_SIZE;
    vmm_map_page(kroot, last_page, kfence_scratch_pa, PTE_R | PTE_W | PTE_G);
    vmm_unmap_page(kroot, last_page);

    kfence_ready = true;
}

bool kfence_is_addr(const void *ptr)
{
    vaddr_t va = (vaddr_t)(uintptr_t)ptr;
    return kfence_ready && va >= KFENCE_POOL_BASE && va < KFENCE_POOL_BASE + KFENCE_POOL_SIZE;
}

static void *kfence_alloc_slot(size_t size, bool right_align, uintptr_t caller_pc)
{
    if (!kfence_ready || size == 0 || size > PAGE_SIZE) {
        return NULL;
    }

    spin_lock(&kfence_lock);

    // Round-robin FIFO: prefer never-used slots, then oldest freed slots.
    size_t chosen = KFENCE_NUM_OBJECTS;
    for (size_t i = 0; i < KFENCE_NUM_OBJECTS; i++) {
        size_t idx = (next_slot + i) % KFENCE_NUM_OBJECTS;
        if (kfence_slots[idx].state == KFENCE_STATE_FREE) {
            chosen = idx;
            break;
        }
    }
    if (chosen == KFENCE_NUM_OBJECTS) {
        for (size_t i = 0; i < KFENCE_NUM_OBJECTS; i++) {
            size_t idx = (next_slot + i) % KFENCE_NUM_OBJECTS;
            if (kfence_slots[idx].state == KFENCE_STATE_FREED) {
                chosen = idx;
                break;
            }
        }
    }
    if (chosen == KFENCE_NUM_OBJECTS) {
        spin_unlock(&kfence_lock);
        return NULL;
    }
    next_slot = (chosen + 1UL) % KFENCE_NUM_OBJECTS;

    struct kfence_meta *m = &kfence_slots[chosen];
    vaddr_t page_va = slot_page_va(chosen);
    size_t aligned = align_up(size, 16);
    size_t offset = (right_align && aligned <= PAGE_SIZE) ? (PAGE_SIZE - aligned) : 0;

    vmm_map_page(vmm_kernel_root(), page_va, m->pa, PTE_R | PTE_W | PTE_G);

    uint8_t *page = (uint8_t *)(uintptr_t)page_va;
    for (size_t off = 0; off < PAGE_SIZE; off++) {
        page[off] = kfence_canary_byte(page_va + off);
    }
    memset(page + offset, 0, size);

    m->addr = page_va + offset;
    m->size = size;
    m->alloc_pc = caller_pc;
    m->free_pc = 0;
    m->alloc_pid = current_pid_safe();
    m->free_pid = 0;
    m->state = KFENCE_STATE_ALLOCATED;
    m->right_align = right_align;

    stats.allocs++;
    stats.active++;

    spin_unlock(&kfence_lock);
    return (void *)(uintptr_t)m->addr;
}

void *kfence_alloc(size_t size, uintptr_t caller_pc)
{
    if (!kfence_ready || size == 0 || size > PAGE_SIZE) {
        return NULL;
    }
    uint64_t now = monotonic_ns();
    uint64_t due = __atomic_load_n(&next_sample_ns, __ATOMIC_RELAXED);
    if (now < due) {
        return NULL;
    }
    if (!__atomic_compare_exchange_n(&next_sample_ns, &due, now + KFENCE_SAMPLE_INTERVAL_NS,
                                        false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return NULL;
    }
    uint64_t seq = __atomic_fetch_add(&alloc_seq, 1, __ATOMIC_RELAXED);
    return kfence_alloc_slot(size, (seq & 1UL) == 0, caller_pc);
}

void *kfence_alloc_forced(size_t size, bool right_align, uintptr_t caller_pc)
{
    return kfence_alloc_slot(size, right_align, caller_pc);
}

bool kfence_free(void *ptr, uintptr_t caller_pc)
{
    if (!kfence_is_addr(ptr)) {
        return false;
    }

    vaddr_t va = (vaddr_t)(uintptr_t)ptr;
    size_t page_idx = (va - KFENCE_POOL_BASE) / PAGE_SIZE;
    bool soft = test_soft_free;

    spin_lock(&kfence_lock);

    if ((page_idx & 1UL) == 0) {
        stats.reports++;
        stats.double_free_reports++;
        spin_unlock(&kfence_lock);
        printf("[KFENCE] invalid free on guard page %p (caller=%lx)\n", ptr, (unsigned long)caller_pc);
        if (!soft) {
            PANIC("KFENCE: invalid free at %p", ptr);
        }
        test_caught_bug = KFENCE_BUG_DOUBLE_FREE;
        return true;
    }

    size_t slot = page_idx / 2UL;
    struct kfence_meta *m = &kfence_slots[slot];
    if (m->state != KFENCE_STATE_ALLOCATED || m->addr != va) {
        uintptr_t alloc_pc = m->alloc_pc;
        uintptr_t free_pc = m->free_pc;
        stats.reports++;
        stats.double_free_reports++;
        spin_unlock(&kfence_lock);
        printf("[KFENCE] double free or invalid free at %p (caller=%lx alloc_pc=%lx free_pc=%lx)\n",
               ptr, (unsigned long)caller_pc, (unsigned long)alloc_pc, (unsigned long)free_pc);
        if (!soft) {
            PANIC("KFENCE: double/invalid free at %p", ptr);
        }
        test_caught_bug = KFENCE_BUG_DOUBLE_FREE;
        return true;
    }

    vaddr_t page_va = slot_page_va(slot);
    size_t obj_off = m->addr - page_va;
    const uint8_t *page = (const uint8_t *)(uintptr_t)page_va;
    bool canary_bad = false;
    size_t bad_off = 0;
    for (size_t off = 0; off < PAGE_SIZE; off++) {
        if (off >= obj_off && off < obj_off + m->size) {
            continue;
        }
        if (page[off] != kfence_canary_byte(page_va + off)) {
            canary_bad = true;
            bad_off = off;
            break;
        }
    }
    if (canary_bad) {
        stats.reports++;
        stats.canary_reports++;
        printf("[KFENCE] memory corruption (canary) at %lx (obj=%lx size=%lu alloc_pc=%lx free_pc=%lx)\n",
               (unsigned long)(page_va + bad_off), (unsigned long)m->addr,
               (unsigned long)m->size, (unsigned long)m->alloc_pc, (unsigned long)caller_pc);
        if (!soft) {
            spin_unlock(&kfence_lock);
            PANIC("KFENCE: canary corruption at %lx", (unsigned long)(page_va + bad_off));
        }
        test_caught_bug = KFENCE_BUG_CANARY;
    }

    vmm_unmap_page(vmm_kernel_root(), page_va);
    m->state = KFENCE_STATE_FREED;
    m->free_pc = caller_pc;
    m->free_pid = current_pid_safe();
    stats.frees++;
    stats.active--;

    spin_unlock(&kfence_lock);

    if (smp_online_count() > 1) {
        smp_tlb_shootdown();
    }
    return true;
}

bool kfence_handle_fault(vaddr_t addr, bool is_write, uintptr_t pc)
{
    if (!kfence_ready || addr < KFENCE_POOL_BASE || addr >= KFENCE_POOL_BASE + KFENCE_POOL_SIZE) {
        return false;
    }

    size_t page_idx = (addr - KFENCE_POOL_BASE) / PAGE_SIZE;
    int bug = KFENCE_BUG_INVALID;
    struct kfence_meta info;
    memset(&info, 0, sizeof(info));
    bool have_info = false;

    if ((page_idx & 1UL) == 1UL) {
        size_t slot = page_idx / 2UL;
        if (kfence_slots[slot].state == KFENCE_STATE_FREED) {
            bug = KFENCE_BUG_UAF;
            info = kfence_slots[slot];
            have_info = true;
            stats.uaf_reports++;
        }
    } else {
        bug = KFENCE_BUG_OOB;
        stats.oob_reports++;
        if (page_idx > 0 && kfence_slots[(page_idx - 1UL) / 2UL].state == KFENCE_STATE_ALLOCATED) {
            info = kfence_slots[(page_idx - 1UL) / 2UL];
            have_info = true;
        } else if ((page_idx / 2UL) < KFENCE_NUM_OBJECTS &&
                   kfence_slots[page_idx / 2UL].state == KFENCE_STATE_ALLOCATED) {
            info = kfence_slots[page_idx / 2UL];
            have_info = true;
        }
    }
    stats.reports++;

    if (have_info) {
        printf("[KFENCE] %s %s at %lx (pc=%lx, obj=%lx size=%lu alloc_pc=%lx free_pc=%lx)\n",
               bug_name(bug), is_write ? "write" : "read", (unsigned long)addr,
               (unsigned long)pc, (unsigned long)info.addr, (unsigned long)info.size,
               (unsigned long)info.alloc_pc, (unsigned long)info.free_pc);
    } else {
        printf("[KFENCE] %s %s at %lx (pc=%lx)\n",
               bug_name(bug), is_write ? "write" : "read", (unsigned long)addr, (unsigned long)pc);
    }

    if (test_expect_fault) {
        test_caught_bug = bug;
        test_expect_fault = false;
        vaddr_t fault_page = addr & ~(PAGE_SIZE - 1UL);
        vmm_map_page(vmm_kernel_root(), fault_page, kfence_scratch_pa, PTE_R | PTE_W | PTE_G);
        return true;
    }

    PANIC("KFENCE: %s %s at %lx (pc=%lx)",
          bug_name(bug), is_write ? "write" : "read", (unsigned long)addr, (unsigned long)pc);
}

void kfence_get_stats(struct kfence_stats *out)
{
    spin_lock(&kfence_lock);
    *out = stats;
    spin_unlock(&kfence_lock);
}

void kfence_test_expect_fault(bool enable)
{
    test_caught_bug = KFENCE_BUG_NONE;
    test_expect_fault = enable;
}

int kfence_test_take_fault(void)
{
    int b = test_caught_bug;
    test_caught_bug = KFENCE_BUG_NONE;
    test_expect_fault = false;
    return b;
}

void kfence_test_set_soft_free(bool enable)
{
    if (enable) {
        test_caught_bug = KFENCE_BUG_NONE;
    }
    test_soft_free = enable;
}

void kfence_test_clear_scratch_page(vaddr_t page_va)
{
    vaddr_t va = page_va & ~(PAGE_SIZE - 1UL);
    if (va < KFENCE_POOL_BASE || va >= KFENCE_POOL_BASE + KFENCE_POOL_SIZE) {
        return;
    }
    vmm_unmap_page(vmm_kernel_root(), va);
    if (smp_online_count() > 1) {
        smp_tlb_shootdown();
    }
}

#endif // CONFIG_KFENCE
