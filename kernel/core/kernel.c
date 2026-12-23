// FILE: kernel/kernel.c
// vOS RV64 kernel entry point

#include "common.h"
#include "format.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "trap.h"
#include "vfs.h"

extern char __bss[], __bss_end[], __stack_top[];
extern const uint8_t _binary_user_init_elf_start[];
extern const uint8_t _binary_user_init_elf_end[];
extern const uint8_t _binary_user_hello_elf_start[];
extern const uint8_t _binary_user_hello_elf_end[];
extern const uint8_t _binary_user_musl_test_elf_start[];
extern const uint8_t _binary_user_musl_test_elf_end[];
extern const uint8_t _binary_user_l25_hello_elf_start[];
extern const uint8_t _binary_user_l25_hello_elf_end[];
extern const uint8_t _binary_user_sh_elf_start[];
extern const uint8_t _binary_user_sh_elf_end[];

static void mm_self_test(void)
{
    size_t free_before = pmm_free_pages();

    paddr_t p1 = alloc_page();
    paddr_t p2 = alloc_page();
    if (p1 == p2 || !is_aligned(p1, PAGE_SIZE) || !is_aligned(p2, PAGE_SIZE)) {
        PANIC("mm_self_test: invalid single-page allocations p1=%lx p2=%lx", p1, p2);
    }
    uint64_t *p1_words = (uint64_t *)(uintptr_t)p1;
    if (p1_words[0] != 0 || p1_words[511] != 0) {
        PANIC("mm_self_test: newly allocated page not zeroed");
    }
    free_page(p1);
    free_page(p2);

    paddr_t block = alloc_pages(4);
    if (!is_aligned(block, PAGE_SIZE)) {
        PANIC("mm_self_test: unaligned multi-page block %lx", block);
    }
    free_pages(block, 4);

    if (pmm_free_pages() != free_before) {
        PANIC("mm_self_test: PMM leak detected (before=%lu after=%lu)",
              free_before, pmm_free_pages());
    }

    paddr_t backing_pa = alloc_page();
    vaddr_t test_va = 0x100000000UL;
    paddr_t root_pt = vmm_kernel_root();

    vmm_map_page(root_pt, test_va, backing_pa, PTE_R | PTE_W);

    paddr_t translated_pa = 0;
    uint64_t translated_flags = 0;
    if (!vmm_translate(root_pt, test_va + 0x128, &translated_pa, &translated_flags) ||
        translated_pa != backing_pa + 0x128 ||
        (translated_flags & (PTE_V | PTE_R | PTE_W)) != (PTE_V | PTE_R | PTE_W)) {
        PANIC("mm_self_test: vmm_translate mismatch pa=%lx flags=%lx",
              translated_pa, translated_flags);
    }

    volatile uint64_t *va_ptr = (volatile uint64_t *)(uintptr_t)test_va;
    volatile uint64_t *pa_ptr = (volatile uint64_t *)(uintptr_t)backing_pa;
    const uint64_t magic = 0xdeadbeefcafebabeUL;
    *va_ptr = magic;
    if (*pa_ptr != magic) {
        PANIC("mm_self_test: Sv39 write/read mismatch got=%lx expected=%lx", *pa_ptr, magic);
    }

    vmm_unmap_page(root_pt, test_va);
    if (vmm_translate(root_pt, test_va, NULL, NULL)) {
        PANIC("mm_self_test: page still mapped after vmm_unmap_page");
    }
    free_page(backing_pa);

    // Quick kheap allocation, coalescing, and zero-fill check.
    char *h1 = (char *)kzalloc(128);
    char *h2 = (char *)kzalloc(256);
    if (!h1 || !h2 || h1[0] != 0 || h2[255] != 0) {
        PANIC("mm_self_test: kheap allocation failed");
    }
    kfree(h1);
    kfree(h2);

    printf("[TEST] mm: PASS (free=%lu/%lu pages, satp=%lx)\n",
           pmm_free_pages(), pmm_total_pages(), READ_CSR(satp));
}

void kernel_main(void)
{
    memset(__bss, 0, (size_t)(__bss_end - __bss));
    printf("%s\n\nWelcome to vOS (RV64)!\n%s", GREEN, CLEAR);

    trap_init();

    pmm_init();
    printf("[INIT] PMM ready: %lu pages (%lu MiB)\n",
           pmm_total_pages(), (pmm_total_pages() * PAGE_SIZE) / (1024 * 1024));

    vmm_init();
    printf("[INIT] Sv39 VMM enabled: root_pt=%lx, satp=%lx\n",
           vmm_kernel_root(), READ_CSR(satp));

    kheap_init();
    mm_self_test();

    vfs_init();
    size_t init_size = (size_t)(_binary_user_init_elf_end - _binary_user_init_elf_start);
    size_t hello_size = (size_t)(_binary_user_hello_elf_end - _binary_user_hello_elf_start);
    size_t musl_size = (size_t)(_binary_user_musl_test_elf_end - _binary_user_musl_test_elf_start);
    size_t l25_size = (size_t)(_binary_user_l25_hello_elf_end - _binary_user_l25_hello_elf_start);
    size_t sh_size = (size_t)(_binary_user_sh_elf_end - _binary_user_sh_elf_start);
    if (vfs_register_ro_file("/bin/init", _binary_user_init_elf_start, init_size) != 0 ||
        vfs_register_ro_file("/bin/hello", _binary_user_hello_elf_start, hello_size) != 0 ||
        vfs_register_ro_file("/bin/musl_test", _binary_user_musl_test_elf_start, musl_size) != 0 ||
        vfs_register_ro_file("/bin/l25_hello", _binary_user_l25_hello_elf_start, l25_size) != 0 ||
        vfs_register_ro_file("/bin/sh", _binary_user_sh_elf_start, sh_size) != 0) {
        PANIC("kernel_main: failed to register /bin images in VFS");
    }
    printf("[INIT] VFS ready (/dev/console, /dev/null, /tmp, /bin/{init,hello,musl_test,l25_hello,sh})\n");

    proc_init();
    timer_init();

    int init_pid = proc_spawn_path("/bin/init");
    if (init_pid <= 0) {
        PANIC("kernel_main: failed to spawn /bin/init (err=%d)", init_pid);
    }

    while (proc_has_runnable_user() || timer_ticks() == 0) {
        if (proc_has_runnable_user()) {
            proc_yield();
        } else {
            WRITE_CSR(sstatus, READ_CSR(sstatus) | SSTATUS_SIE);
            __asm__ __volatile__("wfi");
        }
    }

    int init_exit = -1;
    if (proc_get_exit_code(init_pid, &init_exit) != 0 || init_exit != 0) {
        PANIC("kernel_main: /bin/init exited abnormally (code=%d)", init_exit);
    }

    printf("[TEST] kernel: PASS (init=%d, timer_ticks=%lu)\n", init_exit, timer_ticks());

    for (;;) {
        WRITE_CSR(sstatus, READ_CSR(sstatus) | SSTATUS_SIE);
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
