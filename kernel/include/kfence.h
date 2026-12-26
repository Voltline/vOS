// FILE: kernel/include/kfence.h
// KFENCE: low-overhead sampled guarded heap allocator for catching OOB, UAF,
// double-free, and slack-area corruption in the kernel heap.

#pragma once

#include "common.h"

enum kfence_bug {
    KFENCE_BUG_NONE = 0,
    KFENCE_BUG_OOB,
    KFENCE_BUG_UAF,
    KFENCE_BUG_DOUBLE_FREE,
    KFENCE_BUG_CANARY,
    KFENCE_BUG_INVALID,
};

struct kfence_stats {
    bool enabled;
    uint64_t allocs;
    uint64_t frees;
    uint64_t active;
    uint64_t reports;
    uint64_t oob_reports;
    uint64_t uaf_reports;
    uint64_t double_free_reports;
    uint64_t canary_reports;
};

#ifdef CONFIG_KFENCE

void kfence_init(void);
void *kfence_alloc(size_t size, uintptr_t caller_pc);
void *kfence_alloc_forced(size_t size, bool right_align, uintptr_t caller_pc);
bool kfence_is_addr(const void *ptr);
bool kfence_free(void *ptr, uintptr_t caller_pc);
bool kfence_handle_fault(vaddr_t addr, bool is_write, uintptr_t pc);
void kfence_get_stats(struct kfence_stats *out);

// Self-test hooks (used only by /proc/vos/sanitizers root-only triggers)
void kfence_test_expect_fault(bool enable);
int kfence_test_take_fault(void);
void kfence_test_set_soft_free(bool enable);
void kfence_test_clear_scratch_page(vaddr_t page_va);

#else

static inline void kfence_init(void) {}
static inline void *kfence_alloc(size_t size, uintptr_t caller_pc)
{
    (void)size;
    (void)caller_pc;
    return NULL;
}
static inline void *kfence_alloc_forced(size_t size, bool right_align, uintptr_t caller_pc)
{
    (void)size;
    (void)right_align;
    (void)caller_pc;
    return NULL;
}
static inline bool kfence_is_addr(const void *ptr)
{
    (void)ptr;
    return false;
}
static inline bool kfence_free(void *ptr, uintptr_t caller_pc)
{
    (void)ptr;
    (void)caller_pc;
    return false;
}
static inline bool kfence_handle_fault(vaddr_t addr, bool is_write, uintptr_t pc)
{
    (void)addr;
    (void)is_write;
    (void)pc;
    return false;
}
static inline void kfence_get_stats(struct kfence_stats *out)
{
    memset(out, 0, sizeof(*out));
}
static inline void kfence_test_expect_fault(bool enable) { (void)enable; }
static inline int kfence_test_take_fault(void) { return KFENCE_BUG_NONE; }
static inline void kfence_test_set_soft_free(bool enable) { (void)enable; }
static inline void kfence_test_clear_scratch_page(vaddr_t page_va) { (void)page_va; }

#endif
