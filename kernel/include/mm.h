// FILE: kernel/mm.h
// Physical Memory Manager (PMM) and Virtual Memory Manager (VMM)

#pragma once

#include "arch.h"

#define PAGE_SIZE       4096UL
#define PAGE_SHIFT      12
#define HUGE_PAGE_SIZE  (2UL * 1024 * 1024)
#define HUGE_PAGE_SHIFT 21
#define HUGE_PAGE_PAGES (HUGE_PAGE_SIZE / PAGE_SIZE)

// High 39-bit kernel virtual address slots (L2 indices 256 and 288, unused by user space).
// RISC-V Sv39 sign-extends bit 38 across bits 63..39; AArch64 TTBR0 (T0SZ=25) is zero-extended.
#if defined(__riscv)
#define KFENCE_POOL_BASE   0xffffffc000000000UL // L2 slot 256 (1 GiB window; uses ~2 MiB)
#define KASAN_SHADOW_BASE  0xffffffc800000000UL // L2 slot 288 (1 GiB window; 1:8 shadow for up to 4 GiB RAM)
#else
#define KFENCE_POOL_BASE   0x0000004000000000UL // L2 slot 256 (1 GiB window; uses ~2 MiB)
#define KASAN_SHADOW_BASE  0x0000004800000000UL // L2 slot 288 (1 GiB window; 1:8 shadow for up to 4 GiB RAM)
#endif

// Physical Memory Manager (4 KiB page frames)
// Takes RAM from the device tree; the bitmap and reference counts go at its start.
void pmm_init(const uint8_t *dtb);
// The physical range the PMM manages, including its own metadata.
void pmm_range(paddr_t *start, paddr_t *end);
paddr_t alloc_page(void);
paddr_t alloc_pages(size_t count);     // Panics when out of memory
paddr_t alloc_pages_try(size_t count); // Returns 0 when out of memory
size_t alloc_pages_batch_try(paddr_t *out, size_t count);
paddr_t alloc_pages_aligned_try(size_t count, size_t align_bytes);
paddr_t alloc_huge_page_try(void);
void free_page(paddr_t paddr);
void free_pages(paddr_t paddr, size_t count);
void free_pages_batch(const paddr_t *pages, size_t count);
// Pages start with one reference. free_page() drops one and releases the page with the last.
void page_get(paddr_t paddr);
uint32_t page_refs(paddr_t paddr);
uint32_t page_refs_racy(paddr_t paddr); // 0 for an address that is not an allocated page
size_t pmm_total_pages(void);
size_t pmm_free_pages(void);
bool pmm_free_pages_at_least(size_t min_pages);
struct pmm_pcp_stats {
    uint64_t alloc_hits;
    uint64_t alloc_misses;
    uint64_t free_hits;
    uint64_t drains;
    uint64_t cached_pages;
};
void pmm_get_pcp_stats(struct pmm_pcp_stats *out);

// Virtual Memory Manager (three-level page tables, 39-bit addresses)
void vmm_init(void);
paddr_t vmm_kernel_root(void);
paddr_t vmm_create_table(void);
paddr_t vmm_create_user_table(void); // Returns 0 when out of memory
bool vmm_is_kernel_slot(size_t index); // Top-level entries shared by all address spaces
void vmm_map_page(paddr_t root_pt, vaddr_t va, paddr_t pa, uint64_t flags);
void vmm_map_huge_page(paddr_t root_pt, vaddr_t va, paddr_t pa, uint64_t flags);
void vmm_map_range(paddr_t root_pt, vaddr_t va, paddr_t pa, size_t size, uint64_t flags);
size_t vmm_kernel_huge_pages(void);
void vmm_unmap_page(paddr_t root_pt, vaddr_t va);
bool vmm_translate(paddr_t root_pt, vaddr_t va, paddr_t *out_pa, uint64_t *out_flags);
void vmm_switch(paddr_t root_pt);
void vmm_asid_init(void);
void vmm_asid_switch(paddr_t root_pt);
void vmm_asid_flush(paddr_t root_pt);
void vmm_asid_flush_local(paddr_t root_pt);
void vmm_asid_free(paddr_t root_pt);
size_t vmm_asid_proc_status(char *buf, size_t cap);
ssize_t vmm_asid_proc_command(const char *cmd, size_t len);

// Safe user/kernel memory transfer helpers. For the current address space they fault pages in
// as needed, unless a spinlock is held; then only resident pages are accessible.
bool copy_from_user(paddr_t root_pt, void *dst, vaddr_t src_va, size_t len);
bool copy_to_user(paddr_t root_pt, vaddr_t dst_va, const void *src, size_t len);
bool copy_str_from_user(paddr_t root_pt, char *dst, vaddr_t src_va, size_t max_len);
ssize_t copy_strn_from_user(paddr_t root_pt, char *dst, vaddr_t src_va, size_t max_len);
// Compare-and-exchange on a user word (futexes): 0 if it held *expected and now holds `desired`;
// -EAGAIN with the word's value in *expected; -EFAULT if not writable (or not resident under a
// spinlock: then fault it in with user_fault_in_writable() once no lock is held); -EINVAL if
// unaligned.
int user_cmpxchg_u32(paddr_t root_pt, vaddr_t va, uint32_t *expected, uint32_t desired);
bool user_fault_in_writable(vaddr_t va);

// User address spaces (kernel/mm/vma.c)
struct mm;
struct vnode;
struct file;

#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4
#define MAP_SHARED          0x01
#define MAP_PRIVATE         0x02
#define MAP_FIXED           0x10
#define MAP_ANONYMOUS       0x20
#define MAP_FIXED_NOREPLACE 0x100000
#define MAP_POPULATE        0x8000
#define MS_ASYNC            1
#define MS_INVALIDATE       2
#define MS_SYNC             4
#define MCL_CURRENT         1
#define MCL_FUTURE          2
#define MCL_ONFAULT         4

// Arch-neutral swap/compressed PTE encoding: bit 0 (PTE_V/DESC_VALID) is 0 and bit 58 is 1.
// Neither RISC-V Sv39 nor AArch64 VA39 sets bit 58 on valid or resident PROT_NONE entries.
#define PTE_SWAP_MARKER     (1UL << 58)
#define PTE_SWAP_TYPE_ZPOOL 1U
#define PTE_SWAP_TYPE_DISK  2U

static inline bool pte_is_swap(uint64_t pte)
{
    return (pte & 1UL) == 0 && (pte & PTE_SWAP_MARKER) != 0;
}

static inline uint64_t pte_make_swap(unsigned type, uint32_t slot)
{
    return PTE_SWAP_MARKER | ((uint64_t)(type & 3U) << 56) | ((uint64_t)slot << 12);
}

static inline unsigned pte_swap_type(uint64_t pte)
{
    return (unsigned)((pte >> 56) & 3U);
}

static inline uint32_t pte_swap_slot(uint64_t pte)
{
    return (uint32_t)((pte >> 12) & 0xffffffffUL);
}

static inline bool pte_is_resident(uint64_t pte)
{
    return pte != 0 && !pte_is_swap(pte);
}

struct mm *mm_create(void);          // NULL when out of memory
struct mm *mm_fork(struct mm *mm);   // Copy-on-write duplicate; NULL when out of memory
void mm_destroy(struct mm *mm);     // Drops a reference
// Take down the read-only mappings of `vn`'s clean cached pages in every address space whose
// lock is free, up to `max` pages, so that reclaim can free them; caller holds vn->lock.
size_t mm_unmap_file_pages(struct vnode *vn, size_t max);
size_t mm_reclaim_anon(size_t goal_pages, bool prefer_disk);
// Like mm_reclaim_anon() without prefer_disk, but only into the compressed pool: never takes a
// vnode lock, so a caller may hold one.
size_t mm_compress_anon(size_t goal_pages);
int mm_swapoff_disk(void);
ssize_t mm_proc_control(const char *buf, size_t len);
void mm_get(struct mm *mm);
long mm_access(struct mm *mm, vaddr_t va, void *buf, size_t len, bool write);
size_t mm_maps(struct mm *mm, char *buf, size_t size, const char *exe);
paddr_t mm_root(const struct mm *mm);
void mm_usage(const struct mm *mm, size_t *mapped, size_t *resident); // In pages
size_t mm_proc_status(char *buf, size_t cap);
size_t mm_user_reserve_pages(void);
size_t mm_mem_available_pages(void);
int mm_mempressure_level(void);
void mm_mempressure_check(void);
void mm_mempressure_record_oom(int pid, const char *comm, size_t rss_pages);
short mm_mempressure_poll(short events);
size_t mm_mempressure_status(char *buf, size_t cap);
void mm_set_brk(struct mm *mm, vaddr_t base);
void mm_fault_stats(const struct mm *mm, uint64_t *minflt, uint64_t *peak_pages);
void mm_set_mmap_base(struct mm *mm, vaddr_t base);
int mm_rlimit(struct mm *mm, int resource, const uint64_t *new_lim, uint64_t *old_lim, bool privileged);
vaddr_t mm_find_gap(struct mm *mm, size_t len);
// Resolve a page fault. Returns 0, or the signal to raise with its si_code.
int mm_fault(struct mm *mm, vaddr_t va, int access, int *code);
bool mm_write(struct mm *mm, vaddr_t va, const void *buf, size_t len);
bool mm_futex_key(struct mm *mm, vaddr_t va, uint64_t *key);
// Map part of a program being loaded; `vn` is NULL for zero-filled memory.
int mm_map_program(struct mm *mm, vaddr_t start, vaddr_t end, int prot, struct vnode *vn,
                   uint64_t offset, vaddr_t file_end);
long mm_mmap(struct mm *mm, vaddr_t addr, size_t len, int prot, int flags, struct file *f, int64_t offset);
long mm_munmap(struct mm *mm, vaddr_t addr, size_t len);
long mm_mprotect(struct mm *mm, vaddr_t addr, size_t len, int prot);
long mm_mremap(struct mm *mm, vaddr_t addr, size_t old_len, size_t new_len, int flags);
long mm_msync(struct mm *mm, vaddr_t addr, size_t len, int flags);
long mm_mlock(struct mm *mm, vaddr_t addr, size_t len, bool lock);
long mm_mlockall(struct mm *mm, int flags);
long mm_munlockall(struct mm *mm);
long mm_madvise(struct mm *mm, vaddr_t addr, size_t len, int advice);
vaddr_t mm_brk(struct mm *mm, vaddr_t new_brk);
// Port messages (kernel/proc/port.c): take private anonymous pages copy-on-write, and map them
int mm_take_pages(struct mm *mm, vaddr_t va, size_t len, paddr_t *pages, bool unmap);
int mm_give_pages(struct mm *mm, const paddr_t *pages, size_t n, vaddr_t *out);

// Kernel Heap Allocator
void kheap_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void kfree(void *ptr);
size_t kheap_pages(void); // Pages the kernel heap holds
