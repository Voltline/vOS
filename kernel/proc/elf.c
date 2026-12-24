// FILE: kernel/proc/elf.c
// Maps ELF64 RISC-V programs: static executables, position-independent ones (ET_DYN), and their
// dynamic linker. Pages are loaded on demand.

#include "elf.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "vfs.h"

int elf64_inspect(struct vnode *vn, const uint8_t *header, size_t header_len, struct elf64_load_info *out)
{
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)(const void *)header;
    if (header_len < sizeof(*eh) || eh->e_ident[0] != ELF_MAGIC0 || eh->e_ident[1] != ELF_MAGIC1 ||
        eh->e_ident[2] != ELF_MAGIC2 || eh->e_ident[3] != ELF_MAGIC3 ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_machine != ARCH_ELF_MACHINE || (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) ||
        eh->e_phentsize != sizeof(struct elf64_phdr) || eh->e_phoff % 8 != 0 ||
        eh->e_phoff > header_len || (header_len - eh->e_phoff) / sizeof(struct elf64_phdr) < eh->e_phnum) {
        return -ENOEXEC;
    }

    memset(out, 0, sizeof(*out));
    out->type = eh->e_type;
    out->entry = eh->e_entry;
    out->phent = eh->e_phentsize;
    out->phnum = eh->e_phnum;
    out->lo = ~0UL;
    // An executable's segments must lie below the brk limit; a relocatable one only needs to
    // fit in the address space wherever it goes.
    vaddr_t limit = eh->e_type == ET_EXEC ? USER_BRK_LIMIT : USER_STACK_TOP;
    const struct elf64_phdr *ph = (const struct elf64_phdr *)(const void *)(header + eh->e_phoff);
    for (uint16_t i = 0; i < eh->e_phnum; i++, ph++) {
        if (ph->p_type == PT_INTERP) {
            if (ph->p_filesz < 2 || ph->p_filesz > sizeof(out->interp) || ph->p_offset > header_len ||
                header_len - ph->p_offset < ph->p_filesz || header[ph->p_offset + ph->p_filesz - 1] != '\0') {
                return -ENOEXEC;
            }
            memcpy(out->interp, header + ph->p_offset, ph->p_filesz);
            continue;
        }
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz || ph->p_offset + ph->p_filesz < ph->p_offset ||
            ph->p_offset + ph->p_filesz > vn->size || ph->p_vaddr >= limit || ph->p_memsz > limit ||
            ph->p_vaddr + ph->p_memsz > limit || (ph->p_vaddr - ph->p_offset) % PAGE_SIZE != 0) {
            return -ENOEXEC;
        }
        if (eh->e_phoff >= ph->p_offset && eh->e_phoff < ph->p_offset + ph->p_filesz) {
            out->phdr_va = ph->p_vaddr + (eh->e_phoff - ph->p_offset);
        }
        vaddr_t start = ph->p_vaddr & ~(PAGE_SIZE - 1);
        vaddr_t end = align_up(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
        out->lo = start < out->lo ? start : out->lo;
        out->hi = end > out->hi ? end : out->hi;
    }
    return out->hi ? 0 : -ENOEXEC;
}

int elf64_map(struct mm *mm, struct vnode *vn, const uint8_t *header, vaddr_t bias, struct elf64_load_info *info)
{
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)(const void *)header;
    info->bias = bias;
    info->entry = eh->e_entry + bias;
    info->phdr_va = info->phdr_va ? info->phdr_va + bias : 0;
    const struct elf64_phdr *ph = (const struct elf64_phdr *)(const void *)(header + eh->e_phoff);
    for (uint16_t i = 0; i < eh->e_phnum; i++, ph++) {
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        int prot = ((ph->p_flags & PF_R) ? PROT_READ : 0) | ((ph->p_flags & PF_W) ? PROT_WRITE : 0) |
                   ((ph->p_flags & PF_X) ? PROT_EXEC : 0);
        vaddr_t vaddr = ph->p_vaddr + bias;
        vaddr_t start = vaddr & ~(PAGE_SIZE - 1);
        vaddr_t file_end = vaddr + ph->p_filesz;
        vaddr_t mid = ph->p_filesz ? align_up(file_end, PAGE_SIZE) : start;
        vaddr_t end = align_up(vaddr + ph->p_memsz, PAGE_SIZE);
        int err = 0;
        if (mid > start) {
            // Bytes behind the file contents only matter if they belong to the segment.
            err = mm_map_program(mm, start, mid, prot, vn, ph->p_offset - (vaddr - start),
                                 ph->p_memsz > ph->p_filesz ? file_end : mid);
        }
        if (err == 0 && end > mid) {
            err = mm_map_program(mm, mid, end, prot, NULL, 0, end);
        }
        if (err != 0) {
            return err;
        }
        info->brk_base = end > info->brk_base ? end : info->brk_base;
    }
    return 0;
}
