// FILE: kernel/core/kernel.c
// vOS RV64 kernel entry point (loads /bin/init from persistent vFS over VirtIO-blk)

#include "common.h"
#include "format.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "smp.h"
#include "trap.h"
#include "vfs.h"
#include "vfs_disk.h"
#include "virtio.h"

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

void kernel_main(uint64_t boot_hartid)
{
    memset(__bss, 0, (size_t)(__bss_end - __bss));
    smp_init_boot_hart(boot_hartid);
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

    if (!virtio_blk_init()) {
        PANIC("kernel_main: no VirtIO-blk device found (attach disk.img via QEMU)");
    }
    printf("[INIT] VirtIO-blk ready: %lu sectors (%lu KiB)\n",
           virtio_blk_capacity_sectors(),
           (virtio_blk_capacity_sectors() * VIRTIO_BLK_SECTOR_SIZE) / 1024);

    struct vnode *disk_root = vfs_disk_mount();
    if (!disk_root) {
        PANIC("kernel_main: failed to mount vFS v1 on VirtIO-blk");
    }
    vfs_mount_vnode("/disk", disk_root);

    // Mount /bin, /home, and /usr directly from persistent vFS disk root.
    struct vnode *disk_bin = disk_root->ops->lookup(disk_root, "bin");
    struct vnode *disk_home = disk_root->ops->lookup(disk_root, "home");
    struct vnode *disk_usr = disk_root->ops->lookup(disk_root, "usr");
    if (!disk_bin) {
        PANIC("kernel_main: /bin missing from vFS disk image");
    }
    vfs_mount_vnode("/bin", disk_bin);
    if (disk_home) {
        vfs_mount_vnode("/home", disk_home);
    }
    if (disk_usr) {
        vfs_mount_vnode("/usr", disk_usr);
    }
    printf("[INIT] VFS ready (/dev, /tmp, /disk, /bin, /home mounted on vFS v2)\n");

    proc_init();
    timer_init();
    smp_start_secondary_harts(smp_boot_hartid());
    printf("[INIT] SMP ready: %d hart(s) online (boot hart=%lu)\n",
           smp_online_count(), smp_boot_hartid());

    net_init();
    if (net_ping_gateway()) {
        printf("[TEST] net-icmp: PASS (ping 10.0.2.2 reply ok)\n");
    }

    size_t pages_before_init = pmm_free_pages();
    int init_pid = proc_spawn_path("/bin/init", 0, NULL);
    if (init_pid <= 0) {
        PANIC("kernel_main: failed to spawn /bin/init from disk (err=%d)", init_pid);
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

    printf("[TEST] kernel: PASS (init=%d, timer_ticks=%lu, free_pages=%lu/%lu)\n",
           init_exit, timer_ticks(), pmm_free_pages(), pages_before_init);

    for (;;) {
        WRITE_CSR(sstatus, READ_CSR(sstatus) | SSTATUS_SIE);
        __asm__ __volatile__("wfi");
    }
}

__attribute__((section(".text.boot")))
__attribute__((naked))
void boot(void)
{
    // OpenSBI enters with a0 = hartid, a1 = dtb. Keep a0 intact for kernel_main(boot_hartid).
    __asm__ __volatile__(
        "mv tp, a0\n"
        "la sp, __stack_top\n"
        "j kernel_main\n"
    );
}
