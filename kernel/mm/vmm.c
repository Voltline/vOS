// FILE: kernel/vmm.c
// RISC-V Sv39 three-level virtual memory management

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"

extern char __text_start[], __text_end[];
extern char __rodata_start[], __rodata_end[];
extern char __data_start[], __data_end[];
extern char __free_ram[], __free_ram_end[];

// QEMU virt MMIO: goldfish RTC, PLIC (through the S-mode contexts of 4 harts), and (UART0 at 0x10000000, VirtIO0..7 at 0x10001000..0x10008000)
#define VIRT_MMIO_BASE  0x10000000UL
#define VIRT_MMIO_PAGES 9UL
#define VIRT_RTC_BASE   0x00101000UL
#define VIRT_PLIC_BASE  0x0c000000UL
#define VIRT_PLIC_SIZE  0x00210000UL

static paddr_t kernel_root_pt = 0;

static inline uint64_t pte_make(paddr_t pa, uint64_t flags)
{
    return ((pa >> PAGE_SHIFT) << 10) | flags;
}

static inline paddr_t pte_to_pa(uint64_t pte)
{
    return ((pte >> 10) & 0x00000fffffffffffUL) << PAGE_SHIFT;
}

static inline bool pte_is_leaf(uint64_t pte)
{
    return (pte & (PTE_R | PTE_W | PTE_X)) != 0;
}

static inline size_t va_vpn(vaddr_t va, int level)
{
    return (size_t)((va >> (PAGE_SHIFT + level * 9)) & 0x1ffUL);
}

static inline void sfence_vma(void)
{
    __asm__ __volatile__("sfence.vma" ::: "memory");
}

static inline void sfence_vma_page(vaddr_t va)
{
    __asm__ __volatile__("sfence.vma %0, zero" ::"r"(va) : "memory");
}

paddr_t vmm_create_table(void)
{
    return alloc_page();
}

bool vmm_is_kernel_slot(size_t index)
{
    return index == 2 || index == 3; // RAM at 0x80000000 and the MMIO window at 0xC0000000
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
        if ((entry & PTE_V) == 0) {
            paddr_t next_pt = alloc_page();
            pt[idx] = pte_make(next_pt, PTE_V);
            pt = (uint64_t *)(uintptr_t)next_pt;
        } else {
            if (pte_is_leaf(entry)) {
                PANIC("vmm_map_page: encountered superpage leaf at level %d for va=%lx",
                      level, va);
            }
            pt = (uint64_t *)(uintptr_t)pte_to_pa(entry);
        }
    }

    size_t idx0 = va_vpn(va, 0);
    // Set Accessed (and Dirty for writable pages) proactively for portability.
    uint64_t leaf_flags = flags | PTE_V | PTE_A | ((flags & PTE_W) ? PTE_D : 0);
    pt[idx0] = pte_make(pa, leaf_flags);
    sfence_vma_page(va);
}

void vmm_map_range(paddr_t root_pt, vaddr_t va, paddr_t pa, size_t size, uint64_t flags)
{
    if (!is_aligned(va, PAGE_SIZE) || !is_aligned(pa, PAGE_SIZE) || !is_aligned(size, PAGE_SIZE)) {
        PANIC("vmm_map_range: unaligned va=%lx pa=%lx size=%lx", va, pa, size);
    }
    for (size_t offset = 0; offset < size; offset += PAGE_SIZE) {
        vmm_map_page(root_pt, va + offset, pa + offset, flags);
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
        if ((entry & PTE_V) == 0 || pte_is_leaf(entry)) {
            return;
        }
        pt = (uint64_t *)(uintptr_t)pte_to_pa(entry);
    }

    size_t idx0 = va_vpn(va, 0);
    pt[idx0] = 0;
    sfence_vma_page(va);
}

bool vmm_translate(paddr_t root_pt, vaddr_t va, paddr_t *out_pa, uint64_t *out_flags)
{
    uint64_t *pt = (uint64_t *)(uintptr_t)root_pt;
    for (int level = 2; level >= 0; level--) {
        size_t idx = va_vpn(va, level);
        uint64_t entry = pt[idx];
        if ((entry & PTE_V) == 0) {
            return false;
        }
        if (pte_is_leaf(entry)) {
            paddr_t base_pa = pte_to_pa(entry);
            uint64_t page_mask = (1UL << (PAGE_SHIFT + level * 9)) - 1;
            if (out_pa) {
                *out_pa = (base_pa & ~page_mask) | (va & page_mask);
            }
            if (out_flags) {
                *out_flags = entry & 0xffUL;
            }
            return true;
        }
        pt = (uint64_t *)(uintptr_t)pte_to_pa(entry);
    }
    return false;
}

void vmm_switch(paddr_t root_pt)
{
    if (!is_aligned(root_pt, PAGE_SIZE)) {
        PANIC("vmm_switch: unaligned root page table %lx", root_pt);
    }
    sfence_vma();
    WRITE_CSR(satp, SATP_MODE_SV39 | (root_pt >> PAGE_SHIFT));
    sfence_vma();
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

bool copy_from_user(paddr_t root_pt, void *dst, vaddr_t src_va, size_t len)
{
    return copy_user(root_pt, src_va, (uint8_t *)dst, len, false);
}

bool copy_to_user(paddr_t root_pt, vaddr_t dst_va, const void *src, size_t len)
{
    return copy_user(root_pt, dst_va, (uint8_t *)(uintptr_t)src, len, true);
}

bool copy_str_from_user(paddr_t root_pt, char *dst, vaddr_t src_va, size_t max_len)
{
    if (max_len == 0) {
        return false;
    }
    for (size_t i = 0; i < max_len; i++) {
        char ch = 0;
        if (!copy_from_user(root_pt, &ch, src_va + i, 1)) {
            return false;
        }
        dst[i] = ch;
        if (ch == '\0') {
            return true;
        }
    }
    dst[max_len - 1] = '\0';
    return false;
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
    paddr_t free_ram = (paddr_t)(uintptr_t)__free_ram;
    paddr_t free_ram_end = (paddr_t)(uintptr_t)__free_ram_end;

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

    vmm_map_range(kernel_root_pt, MMIO_VA(VIRT_MMIO_BASE), VIRT_MMIO_BASE,
                  VIRT_MMIO_PAGES * PAGE_SIZE, PTE_R | PTE_W | PTE_G);
    vmm_map_range(kernel_root_pt, MMIO_VA(VIRT_RTC_BASE), VIRT_RTC_BASE,
                  PAGE_SIZE, PTE_R | PTE_W | PTE_G);
    vmm_map_range(kernel_root_pt, MMIO_VA(VIRT_PLIC_BASE), VIRT_PLIC_BASE,
                  VIRT_PLIC_SIZE, PTE_R | PTE_W | PTE_G);

    vmm_switch(kernel_root_pt);
}
