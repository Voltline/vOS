// FILE: kernel/core/kernel.c
// vOS kernel entry point (loads /sbin/init from persistent vFS over VirtIO-blk)

#include "blk.h"
#include "common.h"
#include "format.h"
#include "kasan.h"
#include "kcov.h"
#include "kernel.h"
#include "kfence.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "random.h"
#include "sanitizer.h"
#include "smp.h"
#include "syscall.h"
#include "trap.h"
#include "tty.h"
#include "vfs.h"
#include "vfs_disk.h"
#include "virtio.h"
#include "virtio_mmio.h"
#include "vlang_kernel.h"

extern char __bss[], __bss_end[], __stack_top[];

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
    vaddr_t test_va = 0x3000000000UL; // Unused in the kernel table, outside RAM and MMIO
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

    char *h1 = (char *)kzalloc(128);
    char *h2 = (char *)kzalloc(256);
    if (!h1 || !h2 || h1[0] != 0 || h2[255] != 0) {
        PANIC("mm_self_test: kheap allocation failed");
    }
    kfree(h1);
    kfree(h2);

    printf("[TEST] mm: PASS (free=%lu/%lu pages, mmu=%lx)\n",
           pmm_free_pages(), pmm_total_pages(), arch_mmu_root_reg());
}

__attribute__((no_stack_protector))
void kernel_main(uint64_t boot_hartid, const uint8_t *dtb)
{
    memset(__bss, 0, (size_t)(__bss_end - __bss));
    smp_init_boot_hart(boot_hartid);
    printf("%s\n\nWelcome to vOS (" ARCH_NAME ")!\n%s", GREEN, CLEAR);

    arch_trap_init();

    // Seed the random number generator from the device tree, which includes a fresh rng-seed.
    // It is only reachable until paging is enabled.
    if (dtb) {
        size_t dtb_size = ((size_t)dtb[4] << 24) | ((size_t)dtb[5] << 16) | ((size_t)dtb[6] << 8) | dtb[7];
        random_mix(dtb, dtb_size < 0x100000 ? dtb_size : 0x100000);
    }
    ssp_init();

    pmm_init(dtb);
    printf("[INIT] PMM ready: %lu pages (%lu MiB)\n",
           pmm_total_pages(), (pmm_total_pages() * PAGE_SIZE) / (1024 * 1024));

    vmm_init();
    printf("[INIT] VMM enabled: root_pt=%lx, mmu=%lx\n",
           vmm_kernel_root(), arch_mmu_root_reg());

    kasan_init();
    kheap_init();
    vlang_kernel_init();
    kfence_init();
    kcov_init();
#if defined(CONFIG_KFENCE) || defined(CONFIG_UBSAN) || defined(CONFIG_SSP) || defined(CONFIG_KASAN) || defined(CONFIG_KCOV)
    printf("[INIT] Sanitizers: kfence=%s ubsan=%s ssp=%s kasan=%s kcov=%s (canary_random=%d)\n",
#ifdef CONFIG_KFENCE
           "on",
#else
           "off",
#endif
#ifdef CONFIG_UBSAN
           "on",
#else
           "off",
#endif
#ifdef CONFIG_SSP
           "on",
#else
           "off",
#endif
#ifdef CONFIG_KASAN
           "on",
#else
           "off",
#endif
#ifdef CONFIG_KCOV
           "on",
#else
           "off",
#endif
           ssp_canary_randomized() ? 1 : 0);
#endif
    mm_self_test();
    proc_init();

    if (!virtio_blk_init()) {
        PANIC("kernel_main: no VirtIO-blk device found (attach disk.img via QEMU)");
    }
    blk_init();
    printf("[INIT] VirtIO-blk ready: %lu sectors (%lu KiB)\n",
           virtio_blk_capacity_sectors(),
           (virtio_blk_capacity_sectors() * VIRTIO_BLK_SECTOR_SIZE) / 1024);

    struct vnode *disk_root = vfs_disk_mount();
    if (!disk_root) {
        PANIC("kernel_main: failed to mount vFS v4/v3 on VirtIO-blk");
    }
    vfs_mount(NULL, disk_root);
    virtio_gpu_init();   // Before devfs, which makes /dev/fb0 and /dev/input/* for them
    virtio_input_init();
    virtio_snd_init();
    vfs_init();
    printf("[INIT] VFS ready (vFS v%u root, tmpfs on /tmp, devfs on /dev, procfs on /proc)\n",
           vfs_disk_version());

    tty_init();
    net_init();
    arch_irq_init_cpu(boot_hartid);
    timer_init();
    virtio_blk_irq_ready();
    virtio_gpu_irq_ready();
    smp_start_secondary_harts(smp_boot_hartid());
    printf("[INIT] SMP ready: %d hart(s) online (boot hart=%lu)\n",
           smp_online_count(), smp_boot_hartid());

    if (net_ping_gateway()) {
        printf("[TEST] net-icmp: PASS (ping 10.0.2.2 reply ok)\n");
    }

    size_t pages_before_init = pmm_free_pages();
    int init_pid = proc_spawn_path("/sbin/launchd", 0, NULL);
    if (init_pid <= 0) {
        init_pid = proc_spawn_path("/sbin/init", 0, NULL);
    }
    if (init_pid <= 0) {
        PANIC("kernel_main: failed to spawn /sbin/launchd or /sbin/init from disk (err=%d)", init_pid);
    }

    int init_status = 0;
    while (!proc_exited(init_pid, &init_status)) {
        smp_idle();
    }
    if (init_status != 0) {
        PANIC("kernel_main: /sbin/init exited abnormally (status=%x)", init_status);
    }

    printf("[TEST] kernel: PASS (timer_ticks=%lu, free_pages=%lu/%lu)\n",
           timer_ticks(), pmm_free_pages(), pages_before_init);

    vfs_sync_all();
    arch_system_reset(false);
}
