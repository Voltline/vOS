// FILE: kernel/core/vlang_glue.c
// The vLang core runtime in the kernel (libvlangrt-core: reference counting, strings, containers,
// the f-string buffer). It needs an allocator and the mem* functions, nothing else. The layouts
// below are those of VlangAllocator and vlang_panic_handler in the vLang repository's
// runtime/vlang_abi.h, frozen as ABI v1.

#include "kernel.h"
#include "mm.h"
#include "vlang_kernel.h"

struct vlang_allocator {
    void *(*alloc)(uint64_t size, uint64_t align, void *ctx);
    void (*free)(void *ptr, uint64_t size, void *ctx);
    void *ctx;
};

void vlang_set_allocator(const struct vlang_allocator *a);
extern void (*vlang_panic_handler)(const char *message);

// kmalloc gives 16-byte alignment, which is what the runtime asks for
static void *vlang_kalloc(uint64_t size, uint64_t align, void *ctx)
{
    (void)ctx;
    return align <= 16 ? kmalloc(size) : NULL;
}

static void vlang_kfree(void *ptr, uint64_t size, void *ctx)
{
    (void)size;
    (void)ctx;
    kfree(ptr);
}

// An index out of range, a nil access or an exhausted heap in vLang code: the kernel stops,
// as it does for the same fault in C
static void vlang_kpanic(const char *message)
{
    PANIC("vLang: %s", message);
}

void vlang_kernel_init(void)
{
    static const struct vlang_allocator heap = {vlang_kalloc, vlang_kfree, NULL};
    vlang_set_allocator(&heap);
    vlang_panic_handler = vlang_kpanic;
}
