// FILE: kernel/mm/sanitizer_test.c
// /proc/vos/sanitizers status formatter and root-only self-test triggers.
// Compiled WITH -fstack-protector-strong and -fsanitize=undefined in kernel-san.

#include "kasan.h"
#include "kcov.h"
#include "kernel.h"
#include "kfence.h"
#include "mm.h"
#include "sanitizer.h"
#include "syscall.h"

static size_t append_str(char *buf, size_t pos, size_t cap, const char *s)
{
    while (*s && pos + 1 < cap) {
        buf[pos++] = *s++;
    }
    if (cap > 0) {
        buf[pos] = '\0';
    }
    return pos;
}

static size_t append_u64(char *buf, size_t pos, size_t cap, uint64_t v)
{
    char tmp[24];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) {
        buf[pos++] = tmp[--n];
    }
    if (cap > 0) {
        buf[pos] = '\0';
    }
    return pos;
}

static size_t append_kv(char *buf, size_t pos, size_t cap, const char *key, uint64_t val)
{
    pos = append_str(buf, pos, cap, key);
    pos = append_str(buf, pos, cap, "=");
    pos = append_u64(buf, pos, cap, val);
    return append_str(buf, pos, cap, "\n");
}

size_t sanitizer_proc_status(char *buf, size_t cap)
{
    struct kfence_stats ks;
    kfence_get_stats(&ks);

    size_t pos = 0;
    pos = append_str(buf, pos, cap, "kfence=");
    pos = append_str(buf, pos, cap, ks.enabled ? "on\n" : "off\n");
    pos = append_str(buf, pos, cap, "ubsan=");
    pos = append_str(buf, pos, cap, ubsan_is_enabled() ? "on\n" : "off\n");
    pos = append_str(buf, pos, cap, "ssp=");
    pos = append_str(buf, pos, cap, ssp_is_enabled() ? "on\n" : "off\n");
    pos = append_str(buf, pos, cap, "kasan=");
    pos = append_str(buf, pos, cap, kasan_is_enabled() ? "on\n" : "off\n");
    pos = append_str(buf, pos, cap, "kcov=");
    pos = append_str(buf, pos, cap, kcov_is_enabled() ? "on\n" : "off\n");
    pos = append_kv(buf, pos, cap, "ssp_canary_random", ssp_canary_randomized() ? 1 : 0);
    pos = append_kv(buf, pos, cap, "kfence_allocs", ks.allocs);
    pos = append_kv(buf, pos, cap, "kfence_frees", ks.frees);
    pos = append_kv(buf, pos, cap, "kfence_active", ks.active);
    pos = append_kv(buf, pos, cap, "kfence_reports", ks.reports);
    pos = append_kv(buf, pos, cap, "ubsan_reports", ubsan_report_count());
    pos = append_kv(buf, pos, cap, "kasan_reports", kasan_report_count());
    pos = append_kv(buf, pos, cap, "kasan_quarantine", kheap_quarantine_count());
    return pos;
}

static bool cmd_eq(const char *cmd, size_t len, const char *name)
{
    size_t i = 0;
    while (name[i]) {
        if (i >= len || cmd[i] != name[i]) {
            return false;
        }
        i++;
    }
    return i == len;
}

#ifdef CONFIG_KFENCE
static int run_kfence_oob_write(void)
{
    uint8_t *p = (uint8_t *)kfence_alloc_forced(32, true, (uintptr_t)__builtin_return_address(0));
    if (!p) {
        return -ENOMEM;
    }
    vaddr_t guard_page = ((vaddr_t)(uintptr_t)(p + 32)) & ~(PAGE_SIZE - 1UL);
    kfence_test_expect_fault(true);
    *(volatile uint8_t *)(p + 32) = 0x42;
    int bug = kfence_test_take_fault();
    kfence_test_clear_scratch_page(guard_page);
    kfree(p);
    if (bug != KFENCE_BUG_OOB) {
        return -EIO;
    }
    printf("[TEST] kfence_oob_write: PASS\n");
    return 0;
}

static int run_kfence_oob_read(void)
{
    uint8_t *p = (uint8_t *)kfence_alloc_forced(32, false, (uintptr_t)__builtin_return_address(0));
    if (!p) {
        return -ENOMEM;
    }
    vaddr_t guard_page = ((vaddr_t)(uintptr_t)(p - 1)) & ~(PAGE_SIZE - 1UL);
    kfence_test_expect_fault(true);
    volatile uint8_t v = *(volatile uint8_t *)(p - 1);
    (void)v;
    int bug = kfence_test_take_fault();
    kfence_test_clear_scratch_page(guard_page);
    kfree(p);
    if (bug != KFENCE_BUG_OOB) {
        return -EIO;
    }
    printf("[TEST] kfence_oob_read: PASS\n");
    return 0;
}

static int run_kfence_uaf(void)
{
    uint8_t *p = (uint8_t *)kfence_alloc_forced(64, false, (uintptr_t)__builtin_return_address(0));
    if (!p) {
        return -ENOMEM;
    }
    vaddr_t obj_page = ((vaddr_t)(uintptr_t)p) & ~(PAGE_SIZE - 1UL);
    kfree(p);
    kfence_test_expect_fault(true);
    *(volatile uint8_t *)p = 0x11;
    int bug = kfence_test_take_fault();
    kfence_test_clear_scratch_page(obj_page);
    if (bug != KFENCE_BUG_UAF) {
        return -EIO;
    }
    printf("[TEST] kfence_uaf: PASS\n");
    return 0;
}

static int run_kfence_double_free(void)
{
    uint8_t *p = (uint8_t *)kfence_alloc_forced(64, false, (uintptr_t)__builtin_return_address(0));
    if (!p) {
        return -ENOMEM;
    }
    kfree(p);
    kfence_test_set_soft_free(true);
    kfree(p);
    int bug = kfence_test_take_fault();
    kfence_test_set_soft_free(false);
    if (bug != KFENCE_BUG_DOUBLE_FREE) {
        return -EIO;
    }
    printf("[TEST] kfence_double_free: PASS\n");
    return 0;
}

static int run_kfence_canary(void)
{
    uint8_t *p = (uint8_t *)kfence_alloc_forced(17, false, (uintptr_t)__builtin_return_address(0));
    if (!p) {
        return -ENOMEM;
    }
    p[18] = (uint8_t)(p[18] ^ 0xffU);
    kfence_test_set_soft_free(true);
    kfree(p);
    int bug = kfence_test_take_fault();
    kfence_test_set_soft_free(false);
    if (bug != KFENCE_BUG_CANARY) {
        return -EIO;
    }
    printf("[TEST] kfence_canary: PASS\n");
    return 0;
}
#endif

#ifdef CONFIG_UBSAN
static int run_ubsan_overflow(void)
{
    ubsan_test_begin();
    volatile int32_t a = 0x7fffffff;
    volatile int32_t b = 1;
    volatile int32_t c = a + b;
    (void)c;
    if (ubsan_test_end() < 1) {
        return -EIO;
    }
    printf("[TEST] ubsan_overflow: PASS\n");
    return 0;
}

static int run_ubsan_shift(void)
{
    ubsan_test_begin();
    volatile int32_t a = 1;
    volatile int32_t s = 33;
    volatile int32_t c = a << s;
    (void)c;
    if (ubsan_test_end() < 1) {
        return -EIO;
    }
    printf("[TEST] ubsan_shift: PASS\n");
    return 0;
}

static int run_ubsan_oob(void)
{
    ubsan_test_begin();
    volatile int idx = 5;
    int arr[4] = {1, 2, 3, 4};
    volatile int v = arr[idx];
    (void)v;
    if (ubsan_test_end() < 1) {
        return -EIO;
    }
    printf("[TEST] ubsan_oob: PASS\n");
    return 0;
}
#endif

#ifdef CONFIG_KASAN
static int run_kasan_oob_write(void)
{
    uint8_t *p = (uint8_t *)kmalloc(19);
    if (!p) {
        return -ENOMEM;
    }
    int8_t sh = 0;
    kasan_test_begin();
    *(volatile uint8_t *)(p + 19) = 0x55;
    uint64_t hits = kasan_test_end(&sh);
    kfree(p);
    if (hits < 1) {
        return -EIO;
    }
    printf("[TEST] kasan_oob_write: PASS\n");
    return 0;
}

static int run_kasan_oob_read(void)
{
    uint8_t *p = (uint8_t *)kmalloc(32);
    if (!p) {
        return -ENOMEM;
    }
    int8_t sh = 0;
    kasan_test_begin();
    volatile uint8_t v = *(volatile uint8_t *)(p + 32);
    (void)v;
    uint64_t hits = kasan_test_end(&sh);
    kfree(p);
    if (hits < 1 || sh != KASAN_POISON_RIGHT) {
        return -EIO;
    }
    printf("[TEST] kasan_oob_read: PASS\n");
    return 0;
}

static int run_kasan_underflow(void)
{
    uint8_t *p = (uint8_t *)kmalloc(32);
    if (!p) {
        return -ENOMEM;
    }
    int8_t sh = 0;
    kasan_test_begin();
    volatile uint8_t v = *(volatile uint8_t *)(p - 1);
    (void)v;
    uint64_t hits = kasan_test_end(&sh);
    kfree(p);
    if (hits < 1 || sh != KASAN_POISON_LEFT) {
        return -EIO;
    }
    printf("[TEST] kasan_underflow: PASS\n");
    return 0;
}

static int run_kasan_uaf(void)
{
    uint8_t *p = (uint8_t *)kmalloc(64);
    if (!p) {
        return -ENOMEM;
    }
    p[0] = 7;
    kfree(p);
    int8_t sh = 0;
    kasan_test_begin();
    volatile uint8_t v = *(volatile uint8_t *)p;
    (void)v;
    uint64_t hits = kasan_test_end(&sh);
    if (hits < 1 || sh != KASAN_POISON_FREE) {
        return -EIO;
    }
    printf("[TEST] kasan_uaf: PASS\n");
    return 0;
}

static int run_kasan_memcpy_oob(void)
{
    uint8_t *p = (uint8_t *)kmalloc(16);
    if (!p) {
        return -ENOMEM;
    }
    uint8_t src[24];
    memset(src, 1, sizeof(src));
    int8_t sh = 0;
    kasan_test_begin();
    memcpy(p, src, 20);
    uint64_t hits = kasan_test_end(&sh);
    kfree(p);
    if (hits < 1) {
        return -EIO;
    }
    printf("[TEST] kasan_memcpy_oob: PASS\n");
    return 0;
}
#endif

#ifdef CONFIG_SSP
__attribute__((noinline))
static uint8_t trigger_ssp_overflow(size_t count)
{
    volatile uint8_t buf[32];
    volatile uint8_t *p = buf;
    for (size_t i = 0; i < count; i++) {
        p[i] = 0x41;
    }
    return p[0];
}
#endif

ssize_t sanitizer_proc_command(const char *cmd, size_t len)
{
    while (len > 0 && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r' || cmd[len - 1] == ' ')) {
        len--;
    }

    if (cmd_eq(cmd, len, "kfence_oob_write")) {
#ifdef CONFIG_KFENCE
        int err = run_kfence_oob_write();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kfence_oob_read")) {
#ifdef CONFIG_KFENCE
        int err = run_kfence_oob_read();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kfence_uaf")) {
#ifdef CONFIG_KFENCE
        int err = run_kfence_uaf();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kfence_double_free")) {
#ifdef CONFIG_KFENCE
        int err = run_kfence_double_free();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kfence_canary")) {
#ifdef CONFIG_KFENCE
        int err = run_kfence_canary();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "ubsan_overflow")) {
#ifdef CONFIG_UBSAN
        int err = run_ubsan_overflow();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "ubsan_shift")) {
#ifdef CONFIG_UBSAN
        int err = run_ubsan_shift();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "ubsan_oob")) {
#ifdef CONFIG_UBSAN
        int err = run_ubsan_oob();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kasan_oob_write")) {
#ifdef CONFIG_KASAN
        int err = run_kasan_oob_write();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kasan_oob_read")) {
#ifdef CONFIG_KASAN
        int err = run_kasan_oob_read();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kasan_underflow")) {
#ifdef CONFIG_KASAN
        int err = run_kasan_underflow();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kasan_uaf")) {
#ifdef CONFIG_KASAN
        int err = run_kasan_uaf();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "kasan_memcpy_oob")) {
#ifdef CONFIG_KASAN
        int err = run_kasan_memcpy_oob();
        return err < 0 ? err : (ssize_t)len;
#else
        return -ENOSYS;
#endif
    }
    if (cmd_eq(cmd, len, "ssp_overflow")) {
#ifdef CONFIG_SSP
        volatile uint8_t x = trigger_ssp_overflow(40);
        (void)x;
        return -EIO;
#else
        return -ENOSYS;
#endif
    }
    return -EINVAL;
}
