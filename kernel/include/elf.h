// FILE: kernel/elf.h
// Minimal ELF64 RISC-V loader definitions

#pragma once

#include "common.h"

#define ELF_MAGIC0 0x7f
#define ELF_MAGIC1 'E'
#define ELF_MAGIC2 'L'
#define ELF_MAGIC3 'F'

#define ELFCLASS64 2
#define ELFDATA2LSB 1
#define ET_EXEC    2
#define ET_DYN     3
#define EM_RISCV   243

#define PT_LOAD   1
#define PT_INTERP 3

#define PF_X 0x1
#define PF_W 0x2
#define PF_R 0x4

struct elf64_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed));

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed));

struct elf64_load_info {
    uint16_t type;     // ET_EXEC or ET_DYN
    vaddr_t lo, hi;    // Page-aligned extent of the segments, before relocation
    vaddr_t bias;      // Added to every address of an ET_DYN file
    vaddr_t entry;     // These are relocated
    vaddr_t brk_base;
    vaddr_t phdr_va;
    uint16_t phent;
    uint16_t phnum;
    char interp[128];  // PT_INTERP, or empty
};

struct mm;
struct vnode;

// Check the ELF file in `vn`, whose first bytes are in `header`, and describe it in `out`.
int elf64_inspect(struct vnode *vn, const uint8_t *header, size_t header_len, struct elf64_load_info *out);
// Map the segments of an inspected file, relocated by `bias` (0 for ET_EXEC).
int elf64_map(struct mm *mm, struct vnode *vn, const uint8_t *header, vaddr_t bias, struct elf64_load_info *info);
