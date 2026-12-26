// FILE: kernel/mm/kasan.c
// KASAN runtime: 1:8 shadow memory at KASAN_SHADOW_BASE covering RAM.
// Compiled without KASAN, UBSAN, SSP, or kcov instrumentation.

#include "kasan.h"
#include "kernel.h"
#include "mm.h"

#ifdef CONFIG_KASAN

// Referenced by Clang's KASAN instrumentation (call-based checks).
uintptr_t __asan_shadow_memory_dynamic_address = KASAN_SHADOW_BASE;

static bool kasan_ready = false;
static vaddr_t kasan_ram_start = 0;
static vaddr_t kasan_ram_end = 0;
static volatile uint64_t kasan_reports = 0;
static volatile bool kasan_test_active = false;
static volatile uint64_t kasan_test_hits = 0;
static volatile int8_t kasan_test_last_shadow = 0;

static inline int8_t *shadow_of(vaddr_t addr)
{
    return (int8_t *)(uintptr_t)(KASAN_SHADOW_BASE + ((addr - kasan_ram_start) >> KASAN_SHADOW_SCALE_SHIFT));
}

void kasan_init(void)
{
    paddr_t free_start = 0, free_end = 0;
    pmm_range(&free_start, &free_end);

    kasan_ram_start = RAM_BASE;
    kasan_ram_end = free_end;
    size_t ram_size = (size_t)(kasan_ram_end - kasan_ram_start);
    size_t shadow_bytes = align_up(ram_size >> KASAN_SHADOW_SCALE_SHIFT, PAGE_SIZE);
    size_t shadow_pages = shadow_bytes / PAGE_SIZE;

    paddr_t kroot = vmm_kernel_root();
    for (size_t i = 0; i < shadow_pages; i++) {
        paddr_t pa = alloc_page(); // PMM returns zeroed pages (0x00 = accessible).
        vmm_map_page(kroot, KASAN_SHADOW_BASE + i * PAGE_SIZE, pa, PTE_R | PTE_W | PTE_G);
    }

    kasan_ready = true;
}

bool kasan_is_enabled(void)
{
    return kasan_ready;
}

uint64_t kasan_report_count(void)
{
    return __atomic_load_n(&kasan_reports, __ATOMIC_RELAXED);
}

void kasan_test_begin(void)
{
    __atomic_store_n(&kasan_test_last_shadow, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&kasan_test_hits, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&kasan_test_active, true, __ATOMIC_RELEASE);
}

uint64_t kasan_test_end(int8_t *last_shadow)
{
    __atomic_store_n(&kasan_test_active, false, __ATOMIC_RELEASE);
    if (last_shadow) {
        *last_shadow = __atomic_load_n(&kasan_test_last_shadow, __ATOMIC_ACQUIRE);
    }
    return __atomic_load_n(&kasan_test_hits, __ATOMIC_ACQUIRE);
}

void kasan_poison_range(const void *addr, size_t size, int8_t tag)
{
    if (!kasan_ready || size == 0) {
        return;
    }
    vaddr_t start = (vaddr_t)(uintptr_t)addr;
    vaddr_t end = start + size;
    if (end <= start || start < kasan_ram_start || end > kasan_ram_end) {
        return;
    }
    vaddr_t s = start & ~7UL;
    vaddr_t e = align_up(end, 8UL);
    if (e > kasan_ram_end) {
        e = kasan_ram_end;
    }
    int8_t *sh = shadow_of(s);
    size_t count = (size_t)((e - s) >> KASAN_SHADOW_SCALE_SHIFT);
    for (size_t i = 0; i < count; i++) {
        sh[i] = tag;
    }
}

void kasan_unpoison_range(const void *addr, size_t size)
{
    if (!kasan_ready || size == 0) {
        return;
    }
    vaddr_t start = (vaddr_t)(uintptr_t)addr;
    vaddr_t end = start + size;
    if (end <= start || start < kasan_ram_start || end > kasan_ram_end) {
        return;
    }
    int8_t *sh = shadow_of(start);
    size_t full = size >> KASAN_SHADOW_SCALE_SHIFT;
    for (size_t i = 0; i < full; i++) {
        sh[i] = 0;
    }
    size_t rem = size & 7UL;
    if (rem != 0) {
        sh[full] = (int8_t)rem;
    }
}

static const char *kasan_kind(int8_t s)
{
    switch ((uint8_t)s) {
    case 0xfa: return "heap-buffer-underflow";
    case 0xfb: return "use-after-free";
    case 0xfc: return "heap-buffer-overflow";
    default:
        if (s > 0 && s < 8) {
            return "heap-buffer-overflow";
        }
        return "invalid-access";
    }
}

static void kasan_report(vaddr_t va, size_t size, bool is_write, uintptr_t pc, int8_t s)
{
    __atomic_add_fetch(&kasan_reports, 1, __ATOMIC_RELAXED);
    const char *kind = kasan_kind(s);
    printf("[KASAN] %s (%s of size %lu at %lx, pc=%lx, shadow=0x%02x)\n",
           kind, is_write ? "write" : "read", (unsigned long)size,
           (unsigned long)va, (unsigned long)pc, (unsigned int)(uint8_t)s);

    if (__atomic_load_n(&kasan_test_active, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&kasan_test_last_shadow, s, __ATOMIC_RELEASE);
        __atomic_add_fetch(&kasan_test_hits, 1, __ATOMIC_RELAXED);
        return;
    }

    PANIC("KASAN: %s at %lx (pc=%lx)", kind, (unsigned long)va, (unsigned long)pc);
}

void kasan_check_range(const void *addr, size_t size, bool is_write, uintptr_t pc)
{
    if (!kasan_ready || size == 0) {
        return;
    }
    vaddr_t va = (vaddr_t)(uintptr_t)addr;
    vaddr_t end = va + size;
    if (end <= va || va < kasan_ram_start || end > kasan_ram_end) {
        return;
    }

    // Fast path for single-granule accesses (1..8 bytes).
    if (size <= 8UL && ((va ^ (end - 1UL)) >> KASAN_SHADOW_SCALE_SHIFT) == 0) {
        int8_t s = *shadow_of(va);
        if (s == 0) {
            return;
        }
        if (s > 0 && (int64_t)((end - 1UL) & 7UL) < (int64_t)s) {
            return;
        }
        kasan_report(va, size, is_write, pc, s);
        return;
    }

    for (vaddr_t cur = va; cur < end; ) {
        int8_t s = *shadow_of(cur);
        if (s != 0) {
            size_t off = (size_t)(cur & 7UL);
            vaddr_t next_gran = (cur & ~7UL) + 8UL;
            size_t chunk_end = next_gran < end ? (size_t)(next_gran - (cur & ~7UL)) : (size_t)(end - (cur & ~7UL));
            if (!(s > 0 && chunk_end <= (size_t)s && off < (size_t)s)) {
                kasan_report(cur, size, is_write, pc, s);
                return;
            }
            cur = next_gran;
        } else {
            cur = (cur & ~7UL) + 8UL;
        }
    }
}

#define DEFINE_ASAN_LOAD(n) \
    void __asan_load##n##_noabort(uintptr_t addr) { \
        kasan_check_range((const void *)addr, (n), false, (uintptr_t)__builtin_return_address(0)); \
    } \
    void __asan_load##n(uintptr_t addr) { \
        kasan_check_range((const void *)addr, (n), false, (uintptr_t)__builtin_return_address(0)); \
    }

#define DEFINE_ASAN_STORE(n) \
    void __asan_store##n##_noabort(uintptr_t addr) { \
        kasan_check_range((const void *)addr, (n), true, (uintptr_t)__builtin_return_address(0)); \
    } \
    void __asan_store##n(uintptr_t addr) { \
        kasan_check_range((const void *)addr, (n), true, (uintptr_t)__builtin_return_address(0)); \
    }

DEFINE_ASAN_LOAD(1)
DEFINE_ASAN_LOAD(2)
DEFINE_ASAN_LOAD(4)
DEFINE_ASAN_LOAD(8)
DEFINE_ASAN_LOAD(16)
DEFINE_ASAN_STORE(1)
DEFINE_ASAN_STORE(2)
DEFINE_ASAN_STORE(4)
DEFINE_ASAN_STORE(8)
DEFINE_ASAN_STORE(16)

void __asan_loadN_noabort(uintptr_t addr, size_t size)
{
    kasan_check_range((const void *)addr, size, false, (uintptr_t)__builtin_return_address(0));
}

void __asan_storeN_noabort(uintptr_t addr, size_t size)
{
    kasan_check_range((const void *)addr, size, true, (uintptr_t)__builtin_return_address(0));
}

void __asan_loadN(uintptr_t addr, size_t size)
{
    kasan_check_range((const void *)addr, size, false, (uintptr_t)__builtin_return_address(0));
}

void __asan_storeN(uintptr_t addr, size_t size)
{
    kasan_check_range((const void *)addr, size, true, (uintptr_t)__builtin_return_address(0));
}

void __asan_handle_no_return(void) {}

void __asan_alloca_poison(uintptr_t addr, size_t size)
{
    (void)addr;
    (void)size;
}

void __asan_allocas_unpoison(uintptr_t stack_top, uintptr_t stack_bottom)
{
    (void)stack_top;
    (void)stack_bottom;
}

void __asan_set_shadow_00(uintptr_t addr, size_t size) { (void)addr; (void)size; }
void __asan_set_shadow_f1(uintptr_t addr, size_t size) { (void)addr; (void)size; }
void __asan_set_shadow_f2(uintptr_t addr, size_t size) { (void)addr; (void)size; }
void __asan_set_shadow_f3(uintptr_t addr, size_t size) { (void)addr; (void)size; }
void __asan_set_shadow_f5(uintptr_t addr, size_t size) { (void)addr; (void)size; }
void __asan_set_shadow_f8(uintptr_t addr, size_t size) { (void)addr; (void)size; }

#endif // CONFIG_KASAN
