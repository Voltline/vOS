// FILE: user/init.c
// Phase 3 user-space init process: verifies VFS/tmpfs, writev, brk/mmap, clock, and spawn/wait4

#include "vos_syscall.h"

static void fail(const char *msg)
{
    write_str("[TEST] phase3: FAIL - ");
    write_str(msg);
    write_str("\n");
    sys_exit(1);
}

static int mem_eq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

__attribute__((section(".text.start")))
void _start(void)
{
    // 1. Test writev scatter-gather console output.
    const char *p1 = "[INIT] ";
    const char *p2 = "user init started (Phase 3 verification)\n";
    struct iovec iov[2] = {
        {p1, 7},
        {p2, 41},
    };
    if (sys_writev(1, iov, 2) != 48) {
        fail("writev length mismatch");
    }

    // 2. Test VFS / tmpfs: openat(O_CREAT|O_RDWR|O_TRUNC) -> write -> fstat -> lseek -> read -> close.
    const char *msg = "hello tmpfs from vOS";
    const size_t msg_len = 20;
    long fd = sys_openat(AT_FDCWD, "/tmp/test.txt", O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 3) {
        fail("openat /tmp/test.txt failed");
    }
    if (sys_write((int)fd, msg, msg_len) != (long)msg_len) {
        fail("write /tmp/test.txt failed");
    }

    struct linux_stat st;
    if (sys_fstat((int)fd, &st) != 0 || st.st_size != (int64_t)msg_len) {
        fail("fstat /tmp/test.txt mismatch");
    }
    if (sys_lseek((int)fd, 0, SEEK_SET) != 0) {
        fail("lseek /tmp/test.txt failed");
    }

    char rbuf[32];
    long rlen = sys_read((int)fd, rbuf, sizeof(rbuf));
    if (rlen != (long)msg_len || !mem_eq(rbuf, msg, msg_len)) {
        fail("readback /tmp/test.txt mismatch");
    }
    if (sys_close((int)fd) != 0) {
        fail("close /tmp/test.txt failed");
    }

    // 3. Test brk heap expansion and read/write.
    uint64_t brk0 = (uint64_t)sys_brk(0);
    uint64_t brk1 = (uint64_t)sys_brk(brk0 + 8192);
    if (brk1 != brk0 + 8192) {
        fail("brk expansion failed");
    }
    volatile uint64_t *heap_ptr = (volatile uint64_t *)brk0;
    heap_ptr[0] = 0x1122334455667788UL;
    heap_ptr[1023] = 0x8877665544332211UL;
    if (heap_ptr[0] != 0x1122334455667788UL || heap_ptr[1023] != 0x8877665544332211UL) {
        fail("brk memory verification failed");
    }

    // 4. Test anonymous mmap and munmap.
    long mapped = sys_mmap((void *)0, 8192, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped < 0) {
        fail("mmap failed");
    }
    volatile uint64_t *mp = (volatile uint64_t *)mapped;
    mp[0] = 0xabcdef0123456789UL;
    mp[1023] = 0x9876543210fedcbaUL;
    if (mp[0] != 0xabcdef0123456789UL || mp[1023] != 0x9876543210fedcbaUL) {
        fail("mmap memory verification failed");
    }
    if (sys_munmap((void *)mapped, 8192) != 0) {
        fail("munmap failed");
    }

    // 5. Test clock_gettime.
    struct timespec ts;
    if (sys_clock_gettime(1, &ts) != 0 || (ts.tv_sec == 0 && ts.tv_nsec == 0)) {
        fail("clock_gettime failed");
    }

    // 6. Test ADR-04 spawn from VFS (/bin/hello) + wait4 reaping.
    long c1 = sys_vos_spawn("/bin/hello", (const char *const *)0);
    long c2 = sys_vos_spawn("/bin/hello", (const char *const *)0);
    if (c1 <= 0 || c2 <= 0 || c1 == c2) {
        fail("vos_spawn /bin/hello failed");
    }

    int32_t st1 = -1;
    int32_t st2 = -1;
    if (sys_wait4((int)c1, &st1) != c1 || st1 != 0) {
        fail("wait4 child 1 failed");
    }
    if (sys_wait4((int)c2, &st2) != c2 || st2 != 0) {
        fail("wait4 child 2 failed");
    }

    write_str("[TEST] phase3: PASS\n");

    // 7. Phase 4: Spawn musl-linked standard C executable (/bin/musl_test).
    long cm = sys_vos_spawn("/bin/musl_test", (const char *const *)0);
    if (cm <= 0) {
        fail("vos_spawn /bin/musl_test failed");
    }
    int32_t stm = -1;
    if (sys_wait4((int)cm, &stm) != cm || stm != 0) {
        fail("wait4 /bin/musl_test failed");
    }

    // 8. Phase 5: Spawn native L25 executable (/bin/l25_hello).
    long cl = sys_vos_spawn("/bin/l25_hello", (const char *const *)0);
    if (cl <= 0) {
        fail("vos_spawn /bin/l25_hello failed");
    }
    int32_t stl = -1;
    if (sys_wait4((int)cl, &stl) != cl || stl != 0) {
        fail("wait4 /bin/l25_hello failed");
    }

    // 9. Launch interactive shell (/bin/sh).
    long csh = sys_vos_spawn("/bin/sh", (const char *const *)0);
    if (csh <= 0) {
        fail("vos_spawn /bin/sh failed");
    }
    int32_t stsh = -1;
    if (sys_wait4((int)csh, &stsh) != csh || stsh != 0) {
        fail("wait4 /bin/sh failed");
    }

    sys_exit(0);
}
