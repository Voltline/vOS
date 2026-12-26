// FILE: user/apps/kcov_test.c
// Verify /dev/kcov Linux ABI: init, mmap, enable, PC trace capture, disable, error paths,
// and per-thread isolation.

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define KCOV_INIT_TRACE  0x80086301UL
#define KCOV_ENABLE      0x00006364UL
#define KCOV_DISABLE     0x00006365UL
#define KCOV_TRACE_PC    0UL
#define COVER_SIZE       16384UL

#if defined(__aarch64__)
#define KERNEL_MIN_PC 0x40200000UL
#else
#define KERNEL_MIN_PC 0x80200000UL
#endif

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "kcov_test FAIL: %s (errno=%d)\n", (msg), errno);  \
            return 1;                                                          \
        }                                                                      \
    } while (0)

static int count_unique(const uint64_t *pcs, uint64_t n)
{
    int uniq = 0;
    for (uint64_t i = 0; i < n; i++) {
        int dup = 0;
        for (uint64_t j = 0; j < i; j++) {
            if (pcs[i] == pcs[j]) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            uniq++;
        }
    }
    return uniq;
}

static void *thread_fn(void *arg)
{
    unsigned long *out_count = (unsigned long *)arg;
    int fd = open("/dev/kcov", O_RDWR);
    if (fd < 0) {
        return (void *)1;
    }
    if (ioctl(fd, KCOV_INIT_TRACE, 4096UL) != 0) {
        close(fd);
        return (void *)2;
    }
    uint64_t *cover = (uint64_t *)mmap(NULL, 4096UL * sizeof(uint64_t),
                                       PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (cover == MAP_FAILED) {
        close(fd);
        return (void *)3;
    }
    if (ioctl(fd, KCOV_ENABLE, KCOV_TRACE_PC) != 0) {
        munmap(cover, 4096UL * sizeof(uint64_t));
        close(fd);
        return (void *)4;
    }
    __atomic_store_n(&cover[0], 0, __ATOMIC_RELAXED);
    (void)getpid();
    (void)getuid();
    uint64_t n = __atomic_load_n(&cover[0], __ATOMIC_RELAXED);
    if (ioctl(fd, KCOV_DISABLE, 0) != 0) {
        munmap(cover, 4096UL * sizeof(uint64_t));
        close(fd);
        return (void *)5;
    }
    *out_count = (unsigned long)n;
    munmap(cover, 4096UL * sizeof(uint64_t));
    close(fd);
    return NULL;
}

int main(void)
{
    int fd = open("/dev/kcov", O_RDWR);
    CHECK(fd >= 0, "open /dev/kcov");
    CHECK(ioctl(fd, KCOV_INIT_TRACE, COVER_SIZE) == 0, "KCOV_INIT_TRACE");

    uint64_t *cover = (uint64_t *)mmap(NULL, COVER_SIZE * sizeof(uint64_t),
                                       PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(cover != MAP_FAILED, "mmap /dev/kcov");

    CHECK(ioctl(fd, KCOV_ENABLE, KCOV_TRACE_PC) == 0, "KCOV_ENABLE");
    CHECK(ioctl(fd, KCOV_ENABLE, KCOV_TRACE_PC) == -1 && errno == EBUSY, "double enable EBUSY");

    __atomic_store_n(&cover[0], 0, __ATOMIC_RELAXED);
    (void)getpid();
    struct stat st;
    (void)stat("/etc/hostname", &st);
    int f = open("/etc/hostname", O_RDONLY);
    if (f >= 0) {
        char buf[64];
        (void)read(f, buf, sizeof(buf));
        close(f);
    }

    uint64_t n = __atomic_load_n(&cover[0], __ATOMIC_RELAXED);
    CHECK(n >= 20 && n < COVER_SIZE, "recorded >= 20 PCs");
    for (uint64_t i = 1; i <= n; i++) {
        CHECK(cover[i] >= KERNEL_MIN_PC, "PC in kernel text range");
    }
    int uniq = count_unique(&cover[1], n);
    CHECK(uniq >= 5, "at least 5 unique PCs");

    CHECK(ioctl(fd, KCOV_DISABLE, 0) == 0, "KCOV_DISABLE");
    CHECK(ioctl(fd, KCOV_DISABLE, 0) == -1 && errno == EINVAL, "double disable EINVAL");

    __atomic_store_n(&cover[0], 0, __ATOMIC_RELAXED);
    (void)getpid();
    CHECK(__atomic_load_n(&cover[0], __ATOMIC_RELAXED) == 0, "stopped recording after disable");

    unsigned long tcount = 0;
    pthread_t th;
    CHECK(pthread_create(&th, NULL, thread_fn, &tcount) == 0, "pthread_create");
    void *tret = NULL;
    CHECK(pthread_join(th, &tret) == 0 && tret == NULL, "pthread kcov run");
    CHECK(tcount >= 5, "pthread recorded PCs");

    munmap(cover, COVER_SIZE * sizeof(uint64_t));
    close(fd);
    printf("[TEST] kcov_test: PASS (pcs=%lu, unique=%d, thread_pcs=%lu)\n",
           (unsigned long)n, uniq, tcount);
    return 0;
}
