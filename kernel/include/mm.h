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

#define SATP_MODE_SV39 (8UL << 60)

// Device registers live in a kernel-only window above RAM, so they never collide with
// user address space (which spans 0x0..0x80000000).
#define MMIO_VA(pa) (0xC0000000UL + (pa))

// Physical Memory Manager (4 KiB page frames)
void pmm_init(void);
paddr_t alloc_page(void);
paddr_t alloc_pages(size_t count);
void free_page(paddr_t paddr);
void free_pages(paddr_t paddr, size_t count);
size_t pmm_total_pages(void);
size_t pmm_free_pages(void);

// Virtual Memory Manager (RISC-V Sv39)
void vmm_init(void);
paddr_t vmm_kernel_root(void);
paddr_t vmm_create_table(void);
paddr_t vmm_create_user_table(void);
paddr_t vmm_clone_user_table(paddr_t src_root);
void vmm_destroy_user_table(paddr_t root_pt);
void vmm_map_page(paddr_t root_pt, vaddr_t va, paddr_t pa, uint64_t flags);
void vmm_map_range(paddr_t root_pt, vaddr_t va, paddr_t pa, size_t size, uint64_t flags);
size_t vmm_unmap_user_range(paddr_t root_pt, vaddr_t va, size_t size, bool shared);
void vmm_unmap_page(paddr_t root_pt, vaddr_t va);
bool vmm_translate(paddr_t root_pt, vaddr_t va, paddr_t *out_pa, uint64_t *out_flags);
void vmm_switch(paddr_t root_pt);

// Safe user/kernel memory transfer helpers (validated via Sv39 page tables)
bool copy_from_user(paddr_t root_pt, void *dst, vaddr_t src_va, size_t len);
bool copy_to_user(paddr_t root_pt, vaddr_t dst_va, const void *src, size_t len);
bool copy_str_from_user(paddr_t root_pt, char *dst, vaddr_t src_va, size_t max_len);

// Kernel Heap Allocator
void kheap_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void kfree(void *ptr);
