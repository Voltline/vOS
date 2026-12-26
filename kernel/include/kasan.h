// FILE: kernel/include/kasan.h
// KASAN: Kernel AddressSanitizer shadow memory, heap red zones, and quarantine.

#pragma once

#include "common.h"

#define KASAN_SHADOW_SCALE_SHIFT 3
#define KASAN_REDZONE_SIZE       32UL
#define KASAN_POISON_LEFT        ((int8_t)0xfa)
#define KASAN_POISON_FREE        ((int8_t)0xfb)
#define KASAN_POISON_RIGHT       ((int8_t)0xfc)

#ifdef CONFIG_KASAN

void kasan_init(void);
bool kasan_is_enabled(void);
void kasan_poison_range(const void *addr, size_t size, int8_t tag);
void kasan_unpoison_range(const void *addr, size_t size);
void kasan_check_range(const void *addr, size_t size, bool is_write, uintptr_t pc);
uint64_t kasan_report_count(void);
void kasan_test_begin(void);
uint64_t kasan_test_end(int8_t *last_shadow);
size_t kheap_quarantine_count(void);

#else

static inline void kasan_init(void) {}
static inline bool kasan_is_enabled(void) { return false; }
static inline void kasan_poison_range(const void *addr, size_t size, int8_t tag)
{
    (void)addr;
    (void)size;
    (void)tag;
}
static inline void kasan_unpoison_range(const void *addr, size_t size)
{
    (void)addr;
    (void)size;
}
static inline void kasan_check_range(const void *addr, size_t size, bool is_write, uintptr_t pc)
{
    (void)addr;
    (void)size;
    (void)is_write;
    (void)pc;
}
static inline uint64_t kasan_report_count(void) { return 0; }
static inline void kasan_test_begin(void) {}
static inline uint64_t kasan_test_end(int8_t *last_shadow)
{
    if (last_shadow) {
        *last_shadow = 0;
    }
    return 0;
}
static inline size_t kheap_quarantine_count(void) { return 0; }

#endif
