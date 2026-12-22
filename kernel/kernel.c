// FILE: kernel/kernel.c
// vOS RV64 kernel entry point

#include "common.h"
#include "format.h"
#include "kernel.h"
#include "trap.h"

extern char __bss[], __bss_end[], __stack_top[];

void kernel_main(void)
{
    memset(__bss, 0, (size_t)(__bss_end - __bss));
    printf("%s\n\nWelcome to vOS (RV64)!\n%s", GREEN, CLEAR);

    WRITE_CSR(stvec, (uintptr_t)kernel_entry);

    printf("stack_top=%p, bss=%p..%p\n", __stack_top, __bss, __bss_end);
    printf("1 + 2 = %d, hex32=%x, hex64=%lx\n", 1 + 2, 0x1234abcdU, 0x123456789abcdef0UL);

    for (;;) {
        __asm__ __volatile__("wfi");
    }
}

__attribute__((section(".text.boot")))
__attribute__((naked))
void boot(void)
{
    __asm__ __volatile__(
        "mv sp, %[stack_top]\n"
        "j kernel_main\n"
        :
        : [stack_top] "r"(__stack_top)
    );
}
