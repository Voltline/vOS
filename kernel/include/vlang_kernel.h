// FILE: kernel/include/vlang_kernel.h
// Kernel code written in freestanding vLang (kernel/vl/*.vl) and the vLang core runtime under it
#pragma once

#include "common.h"

// Install the kernel heap as the vLang runtime's allocator and route vLang panics to PANIC.
// Called once, right after kheap_init(), before any vLang code runs.
void vlang_kernel_init(void);

// kernel/vl/cpuinfo.vl: /proc/cpuinfo for `harts` harts into buf; returns the bytes written
uint64_t vl_proc_cpuinfo(uint8_t *buf, uint64_t cap, uint64_t hwcap, int32_t harts);
