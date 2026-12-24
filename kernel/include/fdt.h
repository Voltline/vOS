// FILE: kernel/include/fdt.h
// Minimal flattened device tree reader

#pragma once

#include "common.h"

#define FDT_MAX_RESERVED 16

struct fdt_range {
    uint64_t base;
    uint64_t size;
};

struct fdt_memory {
    uint64_t ram_base; // The first /memory region
    uint64_t ram_size;
    size_t reserved_count;
    struct fdt_range reserved[FDT_MAX_RESERVED]; // The DTB itself, /memreserve/, /reserved-memory
};

// Reads RAM and reserved ranges from the device tree. Must run while the DTB is reachable,
// before paging is enabled.
bool fdt_read_memory(const uint8_t *dtb, struct fdt_memory *mem);
