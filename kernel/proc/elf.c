// FILE: kernel/proc/elf.c
// Maps static ELF64 RISC-V executables; their pages are loaded on demand

#include "elf.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "vfs.h"

int elf64_map(struct mm *mm, struct vnode *vn, const uint8_t *header, size_t header_len,
              struct elf64_load_info *out)
{
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)(const void *)header;
    if (header_len < sizeof(*eh) || eh->e_ident[0] != ELF_MAGIC0 || eh->e_ident[1] != ELF_MAGIC1 ||
        eh->e_ident[2] != ELF_MAGIC2 || eh->e_ident[3] != ELF_MAGIC3 ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB ||
        eh->e_machine != EM_RISCV || eh->e_type != ET_EXEC ||
        eh->e_phentsize != sizeof(struct elf64_phdr) || eh->e_phoff % 8 != 0 ||
        eh->e_phoff > header_len || (header_len - eh->e_phoff) / sizeof(struct elf64_phdr) < eh->e_phnum) {
        return -ENOEXEC;
    }

    memset(out, 0, sizeof(*out));
    out->entry = eh->e_entry;
    out->phent = eh->e_phentsize;
    out->phnum = eh->e_phnum;
    const struct elf64_phdr *ph = (const struct elf64_phdr *)(const void *)(header + eh->e_phoff);
    for (uint16_t i = 0; i < eh->e_phnum; i++, ph++) {
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz || ph->p_offset + ph->p_filesz < ph->p_offset ||
            ph->p_offset + ph->p_filesz > vn->size || ph->p_vaddr >= USER_BRK_LIMIT ||
            ph->p_memsz > USER_BRK_LIMIT || (ph->p_vaddr - ph->p_offset) % PAGE_SIZE != 0) {
            return -ENOEXEC;
        }
        if (eh->e_phoff >= ph->p_offset && eh->e_phoff < ph->p_offset + ph->p_filesz) {
            out->phdr_va = ph->p_vaddr + (eh->e_phoff - ph->p_offset);
        }
        int prot = ((ph->p_flags & PF_R) ? PROT_READ : 0) | ((ph->p_flags & PF_W) ? PROT_WRITE : 0) |
                   ((ph->p_flags & PF_X) ? PROT_EXEC : 0);
        vaddr_t start = ph->p_vaddr & ~(PAGE_SIZE - 1);
        vaddr_t file_end = ph->p_vaddr + ph->p_filesz;
        vaddr_t mid = ph->p_filesz ? align_up(file_end, PAGE_SIZE) : start;
        vaddr_t end = align_up(ph->p_vaddr + ph->p_memsz, PAGE_SIZE);
        int err = 0;
        if (mid > start) {
            // Bytes behind the file contents only matter if they belong to the segment.
            err = mm_map_program(mm, start, mid, prot, vn, ph->p_offset - (ph->p_vaddr - start),
                                 ph->p_memsz > ph->p_filesz ? file_end : mid);
        }
        if (err == 0 && end > mid) {
            err = mm_map_program(mm, mid, end, prot, NULL, 0, end);
        }
        if (err != 0) {
            return err;
        }
        out->brk_base = end > out->brk_base ? end : out->brk_base;
    }
    return out->brk_base ? 0 : -ENOEXEC;
}
