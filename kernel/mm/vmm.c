// FILE: kernel/mm/vmm.c
// Kernel page tables: three levels of 512 entries, 39-bit addresses, identity-mapped RAM

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"

extern char __text_start[], __text_end[];
extern char __rodata_start[], __rodata_end[];
extern char __data_start[], __data_end[];

static paddr_t kernel_root_pt = 0;
static size_t kernel_huge_pages = 0;

size_t vmm_kernel_huge_pages(void)
{
    return kernel_huge_pages;
}

static inline size_t va_vpn(vaddr_t va, int level)
{
    return (size_t)((va >> (PAGE_SHIFT + level * 9)) & 0x1ffUL);
}

paddr_t vmm_create_table(void)
{
    return alloc_page();
}

bool vmm_is_kernel_slot(size_t index)
{
    // 1 GiB slots of RAM from RAM_BASE, the MMIO window, and sanitizer pools.
    return (index >= RAM_BASE >> 30 && index < RAM_MAX_END >> 30) ||
           index == MMIO_WINDOW >> 30 ||
           index == ((KFENCE_POOL_BASE >> 30) & 0x1ffUL) ||
           index == ((KASAN_SHADOW_BASE >> 30) & 0x1ffUL);
}

// Create a root page table for a user address space. The kernel stays mapped, inaccessible to
// user mode, so that traps need no page table switch.
paddr_t vmm_create_user_table(void)
{
    paddr_t user_root = alloc_pages_try(1);
    if (user_root != 0) {
        const uint64_t *kpt = (const uint64_t *)(uintptr_t)kernel_root_pt;
        uint64_t *upt = (uint64_t *)(uintptr_t)user_root;
        for (size_t i = 0; i < 512; i++) {
            if (vmm_is_kernel_slot(i)) {
                upt[i] = kpt[i];
            }
        }
    }
    return user_root;
}

void vmm_map_page(paddr_t root_pt, vaddr_t va, paddr_t pa, uint64_t flags)
{
    if (!is_aligned(va, PAGE_SIZE) || !is_aligned(pa, PAGE_SIZE)) {
        PANIC("vmm_map_page: unaligned va=%lx or pa=%lx", va, pa);
    }
    if ((flags & (PTE_R | PTE_W | PTE_X)) == 0) {
        PANIC("vmm_map_page: leaf mapping must set at least one of R/W/X");
    }

    uint64_t *pt = (uint64_t *)(uintptr_t)root_pt;
    for (int level = 2; level > 0; level--) {
        size_t idx = va_vpn(va, level);
        uint64_t entry = pt[idx];
        if (!pte_valid(entry)) {
            paddr_t next_pt = alloc_page();
            pt[idx] = pte_table(next_pt);
            pt = (uint64_t *)(uintptr_t)next_pt;
        } else {
            if (pte_is_leaf(entry)) {
                PANIC("vmm_map_page: encountered superpage leaf at level %d for va=%lx",
                      level, va);
            }
            pt = (uint64_t *)(uintptr_t)pte_pa(entry);
        }
    }

    size_t idx0 = va_vpn(va, 0);
    // Set Accessed (and Dirty for writable pages) proactively for portability.
    uint64_t leaf_flags = flags | PTE_V | PTE_A | ((flags & PTE_W) ? PTE_D : 0);
    pt[idx0] = pte_make(pa, leaf_flags);
    arch_tlb_flush_page(va);
}

void vmm_map_huge_page(paddr_t root_pt, vaddr_t va, paddr_t pa, uint64_t flags)
{
    if (!is_aligned(va, HUGE_PAGE_SIZE) || !is_aligned(pa, HUGE_PAGE_SIZE)) {
        PANIC("vmm_map_huge_page: unaligned va=%lx or pa=%lx", va, pa);
    }
    if ((flags & (PTE_R | PTE_W | PTE_X)) == 0) {
        PANIC("vmm_map_huge_page: leaf mapping must set at least one of R/W/X");
    }

    uint64_t *pt = (uint64_t *)(uintptr_t)root_pt;
    size_t idx2 = va_vpn(va, 2);
    uint64_t e2 = pt[idx2];
    if (!pte_valid(e2)) {
        paddr_t next_pt = alloc_page();
        pt[idx2] = pte_table(next_pt);
        pt = (uint64_t *)(uintptr_t)next_pt;
    } else {
        if (pte_is_leaf(e2)) {
            PANIC("vmm_map_huge_page: encountered superpage leaf at level 2 for va=%lx", va);
        }
        pt = (uint64_t *)(uintptr_t)pte_pa(e2);
    }

    size_t idx1 = va_vpn(va, 1);
    if (pte_valid(pt[idx1]) && !pte_is_leaf(pt[idx1])) {
        PANIC("vmm_map_huge_page: level 1 entry already points to table for va=%lx", va);
    }
    uint64_t leaf_flags = flags | PTE_V | PTE_A | ((flags & PTE_W) ? PTE_D : 0);
    pt[idx1] = pte_make_huge(pa, leaf_flags);
    if (root_pt == kernel_root_pt) {
        kernel_huge_pages++;
    }
    arch_tlb_flush_page(va);
}

void vmm_map_range(paddr_t root_pt, vaddr_t va, paddr_t pa, size_t size, uint64_t flags)
{
    if (!is_aligned(va, PAGE_SIZE) || !is_aligned(pa, PAGE_SIZE) || !is_aligned(size, PAGE_SIZE)) {
        PANIC("vmm_map_range: unaligned va=%lx pa=%lx size=%lx", va, pa, size);
    }
    for (size_t offset = 0; offset < size; ) {
        if (is_aligned(va + offset, HUGE_PAGE_SIZE) &&
            is_aligned(pa + offset, HUGE_PAGE_SIZE) &&
            size - offset >= HUGE_PAGE_SIZE) {
            vmm_map_huge_page(root_pt, va + offset, pa + offset, flags);
            offset += HUGE_PAGE_SIZE;
        } else {
            vmm_map_page(root_pt, va + offset, pa + offset, flags);
            offset += PAGE_SIZE;
        }
    }
}

void vmm_unmap_page(paddr_t root_pt, vaddr_t va)
{
    if (!is_aligned(va, PAGE_SIZE)) {
        PANIC("vmm_unmap_page: unaligned va=%lx", va);
    }

    uint64_t *pt = (uint64_t *)(uintptr_t)root_pt;
    for (int level = 2; level > 0; level--) {
        size_t idx = va_vpn(va, level);
        uint64_t entry = pt[idx];
        if (!pte_valid(entry) || pte_is_leaf(entry)) {
            return;
        }
        pt = (uint64_t *)(uintptr_t)pte_pa(entry);
    }

    size_t idx0 = va_vpn(va, 0);
    pt[idx0] = 0;
    arch_tlb_flush_page(va);
}

bool vmm_translate(paddr_t root_pt, vaddr_t va, paddr_t *out_pa, uint64_t *out_flags)
{
    uint64_t *pt = (uint64_t *)(uintptr_t)root_pt;
    for (int level = 2; level >= 0; level--) {
        size_t idx = va_vpn(va, level);
        uint64_t entry = pt[idx];
        if (!pte_valid(entry)) {
            return false;
        }
        if (pte_is_leaf(entry)) {
            paddr_t base_pa = pte_pa(entry);
            uint64_t page_mask = (1UL << (PAGE_SHIFT + level * 9)) - 1;
            if (out_pa) {
                *out_pa = (base_pa & ~page_mask) | (va & page_mask);
            }
            if (out_flags) {
                *out_flags = pte_flags(entry) & 0xffUL;
            }
            return true;
        }
        pt = (uint64_t *)(uintptr_t)pte_pa(entry);
    }
    return false;
}

void vmm_switch(paddr_t root_pt)
{
    if (!is_aligned(root_pt, PAGE_SIZE)) {
        PANIC("vmm_switch: unaligned root page table %lx", root_pt);
    }
    vmm_asid_switch(root_pt);
}

paddr_t vmm_kernel_root(void)
{
    return kernel_root_pt;
}

// Find the page behind a user address, faulting it in if that is possible here.
static bool user_page(paddr_t root_pt, vaddr_t va, bool write, paddr_t *pa)
{
    uint64_t need = PTE_U | (write ? PTE_W : PTE_R);
    uint64_t flags = 0;
    if (vmm_translate(root_pt, va, pa, &flags) && (flags & need) == need) {
        return true;
    }
    const struct process *p = proc_current();
    int code;
    return p->root_pt == root_pt && p->group && smp_cpu()->noff == 0 &&
           mm_fault(p->group->mm, va, write ? PROT_WRITE : PROT_READ, &code) == 0 &&
           vmm_translate(root_pt, va, pa, &flags) && (flags & need) == need;
}

static bool copy_user(paddr_t root_pt, vaddr_t va, uint8_t *buf, size_t len, bool to_user)
{
    while (len > 0) {
        paddr_t pa = 0;
        if (!user_page(root_pt, va, to_user, &pa)) {
            return false;
        }
        size_t room = PAGE_SIZE - va % PAGE_SIZE;
        size_t n = len < room ? len : room;
        if (to_user) {
            memcpy((void *)(uintptr_t)pa, buf, n);
        } else {
            memcpy(buf, (const void *)(uintptr_t)pa, n);
        }
        va += n;
        buf += n;
        len -= n;
    }
    return true;
}

int user_cmpxchg_u32(paddr_t root_pt, vaddr_t va, uint32_t *expected, uint32_t desired)
{
    paddr_t pa = 0;
    if (va % sizeof(uint32_t) != 0) {
        return -EINVAL;
    }
    if (!user_page(root_pt, va, true, &pa)) {
        return -EFAULT;
    }
    uint32_t *word = (uint32_t *)(uintptr_t)pa; // The page offset included
    return __atomic_compare_exchange_n(word, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
               ? 0 : -EAGAIN;
}

bool user_fault_in_writable(vaddr_t va)
{
    paddr_t pa = 0;
    return user_page(proc_current()->root_pt, va, true, &pa);
}

bool copy_from_user(paddr_t root_pt, void *dst, vaddr_t src_va, size_t len)
{
    return copy_user(root_pt, src_va, (uint8_t *)dst, len, false);
}

bool copy_to_user(paddr_t root_pt, vaddr_t dst_va, const void *src, size_t len)
{
    return copy_user(root_pt, dst_va, (uint8_t *)(uintptr_t)src, len, true);
}

ssize_t copy_strn_from_user(paddr_t root_pt, char *dst, vaddr_t src_va, size_t max_len)
{
    if (max_len == 0) {
        return -ENAMETOOLONG;
    }
    size_t copied = 0;
    while (copied < max_len) {
        paddr_t pa = 0;
        if (!user_page(root_pt, src_va, false, &pa)) {
            return -EFAULT;
        }
        size_t room = PAGE_SIZE - (src_va % PAGE_SIZE);
        size_t rem = max_len - copied;
        size_t chunk = room < rem ? room : rem;
        const char *src = (const char *)(uintptr_t)pa;
        for (size_t i = 0; i < chunk; i++) {
            char ch = src[i];
            dst[copied++] = ch;
            if (ch == '\0') {
                return (ssize_t)copied;
            }
        }
        src_va += chunk;
    }
    dst[max_len - 1] = '\0';
    return -ENAMETOOLONG;
}

bool copy_str_from_user(paddr_t root_pt, char *dst, vaddr_t src_va, size_t max_len)
{
    return copy_strn_from_user(root_pt, dst, src_va, max_len) > 0;
}

void vmm_init(void)
{
    kernel_root_pt = vmm_create_table();

    paddr_t text_start = (paddr_t)(uintptr_t)__text_start;
    paddr_t text_end = (paddr_t)(uintptr_t)__text_end;
    paddr_t rodata_start = (paddr_t)(uintptr_t)__rodata_start;
    paddr_t rodata_end = (paddr_t)(uintptr_t)__rodata_end;
    paddr_t data_start = (paddr_t)(uintptr_t)__data_start;
    paddr_t data_end = (paddr_t)(uintptr_t)__data_end;
    paddr_t free_ram, free_ram_end;
    pmm_range(&free_ram, &free_ram_end);

    // Identity-map kernel sections with strict W^X permissions.
    vmm_map_range(kernel_root_pt, text_start, text_start,
                  (size_t)(text_end - text_start), PTE_R | PTE_X | PTE_G);
    vmm_map_range(kernel_root_pt, rodata_start, rodata_start,
                  (size_t)(rodata_end - rodata_start), PTE_R | PTE_G);
    vmm_map_range(kernel_root_pt, data_start, data_start,
                  (size_t)(data_end - data_start), PTE_R | PTE_W | PTE_G);

    // Identity-map managed physical RAM so the kernel can manipulate page tables directly.
    vmm_map_range(kernel_root_pt, free_ram, free_ram,
                  (size_t)(free_ram_end - free_ram), PTE_R | PTE_W | PTE_G);

    static const struct { paddr_t base; size_t size; } devices[] = {PLAT_MMIO_REGIONS};
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        vmm_map_range(kernel_root_pt, MMIO_VA(devices[i].base), devices[i].base, devices[i].size,
                      PTE_R | PTE_W | PTE_G | PTE_DEVICE);
    }

    arch_mmu_switch(kernel_root_pt);
    vmm_asid_init();
}
