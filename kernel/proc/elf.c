// FILE: kernel/elf.c
// ELF64 RISC-V static executable loader

#include "elf.h"
#include "kernel.h"
#include "mm.h"

bool elf64_validate(const void *elf_data, size_t elf_size)
{
    if (!elf_data || elf_size < sizeof(struct elf64_ehdr)) {
        return false;
    }
    const uint8_t *bytes = (const uint8_t *)elf_data;
    const struct elf64_ehdr *ehdr = (const struct elf64_ehdr *)bytes;
    if (ehdr->e_ident[0] != ELF_MAGIC0 || ehdr->e_ident[1] != ELF_MAGIC1 ||
        ehdr->e_ident[2] != ELF_MAGIC2 || ehdr->e_ident[3] != ELF_MAGIC3) {
        return false;
    }
    if (ehdr->e_ident[4] != ELFCLASS64 || ehdr->e_ident[5] != ELFDATA2LSB) {
        return false;
    }
    if (ehdr->e_machine != EM_RISCV || ehdr->e_type != ET_EXEC) {
        return false;
    }
    if (ehdr->e_phoff + (uint64_t)ehdr->e_phnum * ehdr->e_phentsize > elf_size) {
        return false;
    }
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const struct elf64_phdr *phdr =
            (const struct elf64_phdr *)(bytes + ehdr->e_phoff + (uint64_t)i * ehdr->e_phentsize);
        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0) {
            continue;
        }
        if (phdr->p_filesz > phdr->p_memsz || phdr->p_offset + phdr->p_filesz > elf_size) {
            return false;
        }
    }
    return true;
}

void elf64_load(paddr_t root_pt, const void *elf_data, size_t elf_size,
                struct elf64_load_info *out_info)
{
    if (!elf_data || elf_size < sizeof(struct elf64_ehdr)) {
        PANIC("elf64_load: image too small (%lu bytes)", elf_size);
    }

    vaddr_t max_end = 0;
    vaddr_t phdr_va = 0;

    const uint8_t *bytes = (const uint8_t *)elf_data;
    const struct elf64_ehdr *ehdr = (const struct elf64_ehdr *)bytes;

    if (ehdr->e_ident[0] != ELF_MAGIC0 || ehdr->e_ident[1] != ELF_MAGIC1 ||
        ehdr->e_ident[2] != ELF_MAGIC2 || ehdr->e_ident[3] != ELF_MAGIC3) {
        PANIC("elf64_load: invalid ELF magic");
    }
    if (ehdr->e_ident[4] != ELFCLASS64 || ehdr->e_ident[5] != ELFDATA2LSB) {
        PANIC("elf64_load: expected 64-bit little-endian ELF");
    }
    if (ehdr->e_machine != EM_RISCV || ehdr->e_type != ET_EXEC) {
        PANIC("elf64_load: unsupported machine=%u type=%u", ehdr->e_machine, ehdr->e_type);
    }
    if (ehdr->e_phoff + (uint64_t)ehdr->e_phnum * ehdr->e_phentsize > elf_size) {
        PANIC("elf64_load: program header table out of bounds");
    }

    size_t pages = 0;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const struct elf64_phdr *phdr =
            (const struct elf64_phdr *)(bytes + ehdr->e_phoff + (uint64_t)i * ehdr->e_phentsize);

        if (phdr->p_type != PT_LOAD || phdr->p_memsz == 0) {
            continue;
        }
        if (phdr_va == 0 && ehdr->e_phoff >= phdr->p_offset &&
            ehdr->e_phoff < phdr->p_offset + phdr->p_filesz) {
            phdr_va = phdr->p_vaddr + (ehdr->e_phoff - phdr->p_offset);
        }
        if (phdr->p_filesz > phdr->p_memsz || phdr->p_offset + phdr->p_filesz > elf_size) {
            PANIC("elf64_load: invalid PT_LOAD segment %u", i);
        }

        uint64_t seg_flags = PTE_U;
        if (phdr->p_flags & PF_R) seg_flags |= PTE_R;
        if (phdr->p_flags & PF_W) seg_flags |= PTE_W;
        if (phdr->p_flags & PF_X) seg_flags |= PTE_X;
        if ((seg_flags & (PTE_R | PTE_W | PTE_X)) == 0) {
            seg_flags |= PTE_R;
        }

        vaddr_t seg_start = phdr->p_vaddr;
        vaddr_t seg_end = phdr->p_vaddr + phdr->p_memsz;
        vaddr_t page_start = seg_start & ~(PAGE_SIZE - 1);
        vaddr_t page_end = align_up(seg_end, PAGE_SIZE);
        if (page_end > max_end) {
            max_end = page_end;
        }

        for (vaddr_t va = page_start; va < page_end; va += PAGE_SIZE) {
            paddr_t pa = 0;
            uint64_t existing_flags = 0;
            if (vmm_translate(root_pt, va, &pa, &existing_flags)) {
                // Reuse already-mapped boundary page and merge permissions.
                vmm_map_page(root_pt, va, pa, existing_flags | seg_flags);
            } else {
                pa = alloc_page();
                pages++;
                vmm_map_page(root_pt, va, pa, seg_flags);
            }

            // Copy overlapping file bytes into this page; trailing BSS remains zeroed.
            vaddr_t file_start = seg_start;
            vaddr_t file_end = seg_start + phdr->p_filesz;
            vaddr_t copy_start = (va > file_start) ? va : file_start;
            vaddr_t copy_end = ((va + PAGE_SIZE) < file_end) ? (va + PAGE_SIZE) : file_end;

            if (copy_start < copy_end) {
                size_t page_off = (size_t)(copy_start - va);
                size_t file_off = (size_t)(phdr->p_offset + (copy_start - seg_start));
                size_t copy_len = (size_t)(copy_end - copy_start);
                memcpy((uint8_t *)(uintptr_t)pa + page_off, bytes + file_off, copy_len);
            }
        }
    }

    if (out_info) {
        out_info->entry = ehdr->e_entry;
        out_info->brk_base = max_end;
        out_info->phdr_va = phdr_va;
        out_info->phent = ehdr->e_phentsize;
        out_info->phnum = ehdr->e_phnum;
        out_info->pages = pages;
    }
}
