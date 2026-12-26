// FILE: kernel/mm/ssp.c
// Kernel stack-smashing protector (-fstack-protector-strong) runtime.
// Compiled without -fstack-protector-strong or -fsanitize=undefined.

#include "kernel.h"
#include "random.h"
#include "sanitizer.h"

// Non-zero compile-time seed in .data (with NUL terminator byte) so any early
// function executes safely before ssp_init() replaces it with CSPRNG entropy.
uintptr_t __stack_chk_guard = 0x595e9fbd94fda700UL;
static bool ssp_randomized = false;

void ssp_init(void)
{
#ifdef CONFIG_SSP
    uint64_t val = 0;
    random_bytes(&val, sizeof(val));
    val &= ~0xffUL;
    if (val == 0) {
        val = 0x595e9fbd94fda700UL;
    }
    __stack_chk_guard = (uintptr_t)val;
    ssp_randomized = true;
#endif
}

bool ssp_is_enabled(void)
{
#ifdef CONFIG_SSP
    return true;
#else
    return false;
#endif
}

bool ssp_canary_randomized(void)
{
    return ssp_randomized;
}

__attribute__((noreturn))
void __stack_chk_fail(void)
{
    printf("[SSP] stack smashing detected (caller=%p)\n", __builtin_return_address(0));
    PANIC("stack-protector: kernel stack corrupted");
}
