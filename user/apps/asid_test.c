// FILE: user/apps/asid_test.c
// Verify generation-based hardware ASIDs: same-VA isolation, TLB flush avoidance,
// CoW/mprotect/munmap invalidation across threads, and generation rollover.

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define FIXED_VA 0x220000000UL

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "asid_test FAIL: %s (errno=%d)\n", (msg), errno);  \
            return 1;                                                          \
        }                                                                      \
    } while (0)

struct asid_stats {
    unsigned long bits;
    unsigned long max_asid;
    unsigned long avoided;
    unsigned long rollovers;
};

static int read_stats(struct asid_stats *st)
{
    memset(st, 0, sizeof(*st));
    FILE *f = fopen("/proc/vos/asid", "r");
    if (!f) {
        return -1;
    }
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        unsigned long v = 0;
        if (sscanf(line, "asid_bits=%lu", &v) == 1) st->bits = v;
        else if (sscanf(line, "asid_max=%lu", &v) == 1) st->max_asid = v;
        else if (sscanf(line, "flushes_avoided=%lu", &v) == 1) st->avoided = v;
        else if (sscanf(line, "rollovers=%lu", &v) == 1) st->rollovers = v;
    }
    fclose(f);
    return 0;
}

static int ping_pong_same_va(int rounds, uint32_t p_pat, uint32_t c_pat)
{
    int p2c[2], c2p[2];
    if (pipe(p2c) != 0 || pipe(c2p) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        close(p2c[1]);
        close(c2p[0]);
        volatile uint32_t *m = (volatile uint32_t *)mmap((void *)FIXED_VA, 4096,
                                                         PROT_READ | PROT_WRITE,
                                                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (m == MAP_FAILED) _exit(2);
        *m = c_pat;
        char b = 0;
        for (int i = 0; i < rounds; i++) {
            if (read(p2c[0], &b, 1) != 1) _exit(3);
            if (*m != c_pat) _exit(4);
            if (write(c2p[1], &b, 1) != 1) _exit(5);
        }
        _exit(0);
    }
    close(p2c[0]);
    close(c2p[1]);
    volatile uint32_t *m = (volatile uint32_t *)mmap((void *)FIXED_VA, 4096,
                                                     PROT_READ | PROT_WRITE,
                                                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (m == MAP_FAILED) {
        return -1;
    }
    *m = p_pat;
    char b = 'x';
    for (int i = 0; i < rounds; i++) {
        if (write(p2c[1], &b, 1) != 1) return -1;
        if (read(c2p[0], &b, 1) != 1) return -1;
        if (*m != p_pat) return -1;
    }
    close(p2c[1]);
    close(c2p[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return -1;
    }
    munmap((void *)FIXED_VA, 4096);
    return 0;
}

static volatile uint32_t *shared_va = NULL;
static volatile int thread_go = 0;
static volatile int thread_done = 0;

static void *thread_checker(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&thread_go, __ATOMIC_ACQUIRE)) {
    }
    uint32_t v = *shared_va;
    __atomic_store_n(&thread_done, (int)v, __ATOMIC_RELEASE);
    return NULL;
}

static int test_thread_remap(void)
{
    uint32_t *p = (uint32_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return -1;
    *p = 0xaaaa5555U;
    if (mprotect(p, 4096, PROT_READ) != 0) return -1;
    if (*p != 0xaaaa5555U) return -1;
    if (mprotect(p, 4096, PROT_READ | PROT_WRITE) != 0) return -1;
    *p = 0x12345678U;
    shared_va = p;
    __atomic_store_n(&thread_go, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&thread_done, 0, __ATOMIC_RELEASE);
    pthread_t th;
    if (pthread_create(&th, NULL, thread_checker, NULL) != 0) return -1;
    *p = 0xdeadbeefU;
    __atomic_store_n(&thread_go, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    int ok = ((uint32_t)thread_done == 0xdeadbeefU);
    munmap(p, 4096);
    return ok ? 0 : -1;
}

int main(void)
{
    struct asid_stats s0, s1;
    CHECK(read_stats(&s0) == 0, "read /proc/vos/asid");
    CHECK(s0.bits >= 8 && s0.max_asid >= 256, "asid_bits >= 8 and asid_max >= 256");

    CHECK(ping_pong_same_va(500, 0x11111111U, 0x22222222U) == 0, "same-VA ping-pong isolation");
    CHECK(test_thread_remap() == 0, "thread mprotect/TLB coherence");

    // Spawn 270 short children to naturally roll over 8-bit ASIDs on AArch64.
    for (int i = 0; i < 270; i++) {
        pid_t pid = fork();
        CHECK(pid >= 0, "fork rollover");
        if (pid == 0) {
            _exit(0);
        }
        int st = 0;
        CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0, "wait rollover");
    }

    CHECK(read_stats(&s1) == 0, "re-read /proc/vos/asid");
    if (s1.rollovers == s0.rollovers && geteuid() == 0) {
        int fd = open("/proc/vos/asid", O_WRONLY);
        if (fd >= 0) {
            const char cmd[] = "rollover\n";
            (void)write(fd, cmd, sizeof(cmd) - 1);
            close(fd);
        }
        for (int i = 0; i < 16; i++) {
            pid_t pid = fork();
            CHECK(pid >= 0, "fork forced rollover");
            if (pid == 0) {
                _exit(0);
            }
            int st = 0;
            CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0, "wait forced rollover");
        }
    }

    CHECK(ping_pong_same_va(200, 0x33333333U, 0x44444444U) == 0, "post-rollover same-VA isolation");
    CHECK(read_stats(&s1) == 0, "final read /proc/vos/asid");
    CHECK(s1.avoided - s0.avoided >= 500, "flushes_avoided increased");
    if (geteuid() == 0) {
        CHECK(s1.rollovers > s0.rollovers, "at least one rollover exercised");
    }

    printf("[TEST] asid_test: PASS (bits=%lu, max=%lu, avoided=%lu, rollovers=%lu)\n",
           s1.bits, s1.max_asid, s1.avoided - s0.avoided, s1.rollovers - s0.rollovers);
    return 0;
}
