// FILE: toolchain/l25_vos_stubs.c
// Single-threaded vOS runtime shims for L25 thread pool hooks (pre-pthread phase)

#include <stddef.h>

void l25_thread_pool_init(void)
{
    // No-op until multi-threaded pthread support is enabled on vOS.
}

void l25_thread_spawn(void (*fn)(void *), void *arg)
{
    if (fn) {
        fn(arg);
    }
}

void l25_thread_pool_shutdown(void)
{
    // No-op.
}
