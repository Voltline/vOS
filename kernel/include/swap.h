// FILE: kernel/include/swap.h
// Anonymous-page compression pool (zpool) and disk swap area (Phase 27 N4a).

#pragma once

#include "kernel.h"

struct swap_stats {
    uint64_t zpool_stored_pages;
    uint64_t zpool_backing_pages;
    uint64_t zpool_compresses;
    uint64_t zpool_decompresses;
    uint64_t zpool_rejected;
    uint64_t zpool_dir_pages;
    uint64_t zpool_zero_stores;
    uint64_t zpool_zero_loads;
    uint64_t disk_total_pages;
    uint64_t disk_used_pages;
    uint64_t disk_swapouts;
    uint64_t disk_swapins;
};

int swap_zpool_store(paddr_t pa, uint32_t *out_slot);
int swap_zpool_load(uint32_t slot, paddr_t dst_pa);

bool swap_disk_active(void);
size_t swap_disk_total_pages(void);
int swap_disk_store(paddr_t pa, uint32_t *out_slot);
int swap_disk_load(uint32_t slot, paddr_t dst_pa);

void swap_get(unsigned type, uint32_t slot);
void swap_put(unsigned type, uint32_t slot);

void swap_get_stats(struct swap_stats *out);

long sys_swapon(vaddr_t path_va, int flags);
long sys_swapoff(vaddr_t path_va);
