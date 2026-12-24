// FILE: kernel/mm.h
// Physical Memory Manager (PMM) and Sv39 Virtual Memory Manager (VMM)

#pragma once

#include "common.h"

#define PAGE_SIZE  4096UL
#define PAGE_SHIFT 12

// Sv39 Page Table Entry (PTE) flags
#define PTE_V (1UL << 0) // Valid
#define PTE_R (1UL << 1) // Readable
#define PTE_W (1UL << 2) // Writable
#define PTE_X (1UL << 3) // Executable
#define PTE_U (1UL << 4) // User-mode accessible
#define PTE_G (1UL << 5) // Global mapping
#define PTE_A (1UL << 6) // Accessed
#define PTE_D (1UL << 7) // Dirty

#define PTE_TO_PA(e)   ((((e) >> 10) & 0xfffffffffffUL) << PAGE_SHIFT)
#define PTE_FROM_PA(pa) (((pa) >> PAGE_SHIFT) << 10)

#define SATP_MODE_SV39 (8UL << 60)

// The kernel owns 0x80000000..0x200000000 in every address space (see proc.h): RAM is
// identity-mapped from 0x80000000 up to RAM_MAX_END, and device registers sit in a 1 GiB window
// after it.
#define RAM_MAX_END     0x180000000UL // 4 GiB of RAM
#define MMIO_WINDOW     0x180000000UL
#define MMIO_VA(pa)     (MMIO_WINDOW + (pa))

// Physical Memory Manager (4 KiB page frames)
// Takes RAM from the device tree; the bitmap and reference counts go at its start.
void pmm_init(const uint8_t *dtb);
// The physical range the PMM manages, including its own metadata.
void pmm_range(paddr_t *start, paddr_t *end);
paddr_t alloc_page(void);
paddr_t alloc_pages(size_t count);     // Panics when out of memory
paddr_t alloc_pages_try(size_t count); // Returns 0 when out of memory
void free_page(paddr_t paddr);
void free_pages(paddr_t paddr, size_t count);
// Pages start with one reference. free_page() drops one and releases the page with the last.
void page_get(paddr_t paddr);
uint32_t page_refs(paddr_t paddr);
size_t pmm_total_pages(void);
size_t pmm_free_pages(void);

// Virtual Memory Manager (RISC-V Sv39)
void vmm_init(void);
paddr_t vmm_kernel_root(void);
paddr_t vmm_create_table(void);
paddr_t vmm_create_user_table(void); // Returns 0 when out of memory
bool vmm_is_kernel_slot(size_t index); // Top-level entries shared by all address spaces
void vmm_map_page(paddr_t root_pt, vaddr_t va, paddr_t pa, uint64_t flags);
void vmm_map_range(paddr_t root_pt, vaddr_t va, paddr_t pa, size_t size, uint64_t flags);
void vmm_unmap_page(paddr_t root_pt, vaddr_t va);
bool vmm_translate(paddr_t root_pt, vaddr_t va, paddr_t *out_pa, uint64_t *out_flags);
void vmm_switch(paddr_t root_pt);

// Safe user/kernel memory transfer helpers. For the current address space they fault pages in
// as needed, unless a spinlock is held; then only resident pages are accessible.
bool copy_from_user(paddr_t root_pt, void *dst, vaddr_t src_va, size_t len);
bool copy_to_user(paddr_t root_pt, vaddr_t dst_va, const void *src, size_t len);
bool copy_str_from_user(paddr_t root_pt, char *dst, vaddr_t src_va, size_t max_len);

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

struct mm *mm_create(void);          // NULL when out of memory
struct mm *mm_fork(struct mm *mm);   // Copy-on-write duplicate; NULL when out of memory
void mm_destroy(struct mm *mm);     // Drops a reference
void mm_get(struct mm *mm);
long mm_access(struct mm *mm, vaddr_t va, void *buf, size_t len, bool write);
size_t mm_maps(struct mm *mm, char *buf, size_t size, const char *exe);
paddr_t mm_root(const struct mm *mm);
void mm_usage(const struct mm *mm, size_t *mapped, size_t *resident); // In pages
void mm_set_brk(struct mm *mm, vaddr_t base);
void mm_fault_stats(const struct mm *mm, uint64_t *minflt, uint64_t *peak_pages);
void mm_set_mmap_base(struct mm *mm, vaddr_t base);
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
long mm_msync(struct mm *mm, vaddr_t addr, size_t len);
long mm_madvise(struct mm *mm, vaddr_t addr, size_t len, int advice);
vaddr_t mm_brk(struct mm *mm, vaddr_t new_brk);

// Kernel Heap Allocator
void kheap_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void kfree(void *ptr);
