// FILE: user/apps/swap_test.c
// Phase 27 step N4a test: anonymous-page Clock/LRU aging, zpool compression & swap-in,
// fork/mprotect/munmap with compressed pages, huge-page split + reclaim, and disk swap
// via SYS_swapon (224) / SYS_swapoff (225).

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_swapon
#define SYS_swapon 224
#endif
#ifndef SYS_swapoff
#define SYS_swapoff 225
#endif

#define PAGE_SZ 4096UL
#define SWAP_FILE "/root/swapfile.test"
#define BAD_SWAP  "/tmp/badswap.test"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "swap_test:%d: FAIL: %s (errno=%d)\n", __LINE__, #cond, errno); \
        return 1; \
    } \
} while (0)

static long read_kv(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    char line[256];
    size_t klen = strlen(key);
    long val = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0 &&
            (line[klen] == ' ' || line[klen] == '\t' || line[klen] == ':' || line[klen] == '=')) {
            const char *p = line + klen;
            while (*p == ' ' || *p == '\t' || *p == ':' || *p == '=') {
                p++;
            }
            val = strtol(p, NULL, 10);
            break;
        }
    }
    fclose(f);
    return val;
}

static int write_cmd(const char *cmd)
{
    int fd = open("/proc/vos/mm", O_WRONLY);
    if (fd < 0) {
        return -1;
    }
    size_t len = strlen(cmd);
    ssize_t n = write(fd, cmd, len);
    close(fd);
    return (n == (ssize_t)len) ? 0 : -1;
}

static void fill_compressible_page(uint8_t *pg, uint32_t idx)
{
    uint32_t *w = (uint32_t *)(void *)pg;
    uint32_t pattern = 0x10203000U ^ (idx & 0xffU);
    for (size_t i = 0; i < PAGE_SZ / 4; i++) {
        w[i] = pattern;
    }
    w[0] = idx;
    w[256] = idx ^ 0xa5a5a5a5U;
    w[512] = idx + 17U;
    w[1022] = ~idx;
}

static int check_compressible_page(const uint8_t *pg, uint32_t idx)
{
    const uint32_t *w = (const uint32_t *)(const void *)pg;
    uint32_t pattern = 0x10203000U ^ (idx & 0xffU);
    if (w[0] != idx || w[256] != (idx ^ 0xa5a5a5a5U) ||
        w[512] != idx + 17U || w[1022] != ~idx) {
        return -1;
    }
    for (size_t i = 1; i < PAGE_SZ / 4; i++) {
        if (i == 256 || i == 512 || i == 1022) {
            continue;
        }
        if (w[i] != pattern) {
            return -1;
        }
    }
    return 0;
}

static uint64_t fill_random_page(uint8_t *pg, uint64_t seed)
{
    uint64_t *w = (uint64_t *)(void *)pg;
    uint64_t s = seed ? seed : 0x9e3779b97f4a7c15ULL;
    uint64_t sum = 0;
    for (size_t i = 0; i < PAGE_SZ / 8; i++) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        w[i] = s;
        sum ^= s + (uint64_t)i;
    }
    return sum;
}

static uint64_t checksum_page(const uint8_t *pg)
{
    const uint64_t *w = (const uint64_t *)(const void *)pg;
    uint64_t sum = 0;
    for (size_t i = 0; i < PAGE_SZ / 8; i++) {
        sum ^= w[i] + (uint64_t)i;
    }
    return sum;
}

// Zero pages need independent writable mappings after fork even though
// every swapped PTE carries the same payload-free marker.
static int test_zero_pages(void)
{
    const size_t pages = 1024;
    size_t bytes = pages * PAGE_SZ;
    volatile uint8_t *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(buf != MAP_FAILED);
    for (size_t i = 0; i < pages; i++) buf[i * PAGE_SZ] = 0;
    buf[bytes - 1] = 87;
    long refaults = read_kv("/proc/vos/mm", "anon_refaults");
    CHECK(refaults >= 0);
    long stored = read_kv("/proc/vos/mm", "zpool_zero_stores");
    long loaded = read_kv("/proc/vos/mm", "zpool_zero_loads");
    CHECK(stored >= 0 && loaded >= 0);
    CHECK(write_cmd("reclaim 2048\n") == 0);
    long delta = read_kv("/proc/vos/mm", "zpool_zero_stores") - stored;
    CHECK(delta >= 512);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        for (size_t i = 0; i < pages; i++) {
            if (buf[i * PAGE_SZ] != 0) _exit(2);
            buf[i * PAGE_SZ] = 9;
        }
        _exit(buf[bytes - 1] == 87 ? 0 : 3);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(mprotect((void *)buf, bytes, PROT_READ) == 0);
    for (size_t i = 0; i < bytes - 1; i++) CHECK(buf[i] == 0);
    CHECK(buf[bytes - 1] == 87);
    CHECK(munmap((void *)buf, bytes) == 0);
    long loads = read_kv("/proc/vos/mm", "zpool_zero_loads") - loaded;
    CHECK(loads >= 1024);
    CHECK(read_kv("/proc/vos/mm", "anon_refaults") >= refaults + 1024);
    printf("swap_test: zero stores=%ld loads=%ld\n", delta, loads);
    return 0;
}

static int test_zpool_basic(void)
{
    const size_t npages = 1024;
    const size_t bytes = npages * PAGE_SZ;
    uint8_t *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(buf != MAP_FAILED);
    for (size_t i = 0; i < npages; i++) {
        fill_compressible_page(buf + i * PAGE_SZ, (uint32_t)i);
    }

    long scanned = read_kv("/proc/vos/mm", "anon_scanned");
    long freed = read_kv("/proc/vos/mm", "anon_freed");
    long comp_before = read_kv("/proc/vos/mm", "zpool_compresses");
    long decomp_before = read_kv("/proc/vos/mm", "zpool_decompresses");
    CHECK(comp_before >= 0 && decomp_before >= 0);

    CHECK(write_cmd("reclaim 2048\n") == 0);

    CHECK(scanned >= 0 && read_kv("/proc/vos/mm", "anon_scanned") > scanned);
    CHECK(freed >= 0 && read_kv("/proc/vos/mm", "anon_freed") > freed);
    long comp_after = read_kv("/proc/vos/mm", "zpool_compresses");
    long stored = read_kv("/proc/vos/mm", "zpool_stored_pages");
    long backing_kb = read_kv("/proc/vos/mm", "zpool_backing_kb");
    printf("swap_test: zpool comp=%ld->%ld stored=%ld backing=%ldKB\n",
           comp_before, comp_after, stored, backing_kb);
    CHECK(comp_after >= comp_before + 512);
    CHECK(stored > 0);
    CHECK(backing_kb < stored * 4);

    for (size_t i = 0; i < npages; i++) {
        CHECK(check_compressible_page(buf + i * PAGE_SZ, (uint32_t)i) == 0);
    }
    long decomp_after = read_kv("/proc/vos/mm", "zpool_decompresses");
    CHECK(decomp_after >= decomp_before + 512);

    CHECK(munmap(buf, bytes) == 0);
    return 0;
}

static int test_fork_mprotect_munmap(void)
{
    const size_t npages = 256;
    const size_t bytes = npages * PAGE_SZ;
    uint8_t *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(buf != MAP_FAILED);
    for (size_t i = 0; i < npages; i++) {
        fill_compressible_page(buf + i * PAGE_SZ, (uint32_t)(5000 + i));
    }
    CHECK(write_cmd("reclaim 1024\n") == 0);
    long stored_before = read_kv("/proc/vos/mm", "zpool_stored_pages");
    CHECK(stored_before >= 0);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        for (size_t i = 0; i < npages; i++) {
            if (check_compressible_page(buf + i * PAGE_SZ, (uint32_t)(5000 + i)) != 0) {
                _exit(2);
            }
        }
        for (size_t i = 0; i < npages / 2; i++) {
            fill_compressible_page(buf + i * PAGE_SZ, (uint32_t)(9000 + i));
        }
        _exit(0);
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    CHECK(mprotect(buf, bytes, PROT_READ) == 0);
    for (size_t i = 0; i < npages; i++) {
        CHECK(check_compressible_page(buf + i * PAGE_SZ, (uint32_t)(5000 + i)) == 0);
    }
    CHECK(mprotect(buf, bytes, PROT_READ | PROT_WRITE) == 0);

    CHECK(write_cmd("reclaim 1024\n") == 0);
    long stored_after_reclaim = read_kv("/proc/vos/mm", "zpool_stored_pages");
    CHECK(munmap(buf, bytes) == 0);
    long stored_after_unmap = read_kv("/proc/vos/mm", "zpool_stored_pages");
    CHECK(stored_after_unmap <= stored_after_reclaim);
    return 0;
}

static int test_disk_swap(void)
{
    // 1. tmpfs swap file must be rejected with EINVAL.
    int bfd = open(BAD_SWAP, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(bfd >= 0);
    CHECK(ftruncate(bfd, 256 * 1024) == 0);
    close(bfd);
    errno = 0;
    long r = syscall(SYS_swapon, BAD_SWAP, 0);
    CHECK(r == -1 && errno == EINVAL);
    unlink(BAD_SWAP);

    // 2. Create 4 MiB swap file on disk vFS.
    unlink(SWAP_FILE);
    int fd = open(SWAP_FILE, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    uint8_t zero[PAGE_SZ];
    memset(zero, 0, sizeof(zero));
    for (size_t i = 0; i < 1024; i++) {
        CHECK(write(fd, zero, PAGE_SZ) == (ssize_t)PAGE_SZ);
    }
    close(fd);

    CHECK(syscall(SYS_swapon, SWAP_FILE, 0) == 0);
    long swap_total = read_kv("/proc/meminfo", "SwapTotal");
    CHECK(swap_total >= 4000);

    // 3. Allocate 256 incompressible pages with known checksums.
    const size_t npages = 256;
    const size_t bytes = npages * PAGE_SZ;
    uint64_t *sums = malloc(npages * sizeof(uint64_t));
    CHECK(sums != NULL);
    uint8_t *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(buf != MAP_FAILED);
    for (size_t i = 0; i < npages; i++) {
        sums[i] = fill_random_page(buf + i * PAGE_SZ, 0x123456789abcdef0ULL ^ (i * 0x100000001b3ULL));
    }

    long outs_before = read_kv("/proc/vos/mm", "swap_outs");
    CHECK(write_cmd("reclaim_disk 2048\n") == 0);
    long outs_after = read_kv("/proc/vos/mm", "swap_outs");
    long used_kb = read_kv("/proc/vos/mm", "swap_used_kb");
    printf("swap_test: disk swap outs=%ld->%ld used=%ldKB total=%ldKB\n",
           outs_before, outs_after, used_kb, swap_total);
    CHECK(outs_after >= outs_before + 128);
    CHECK(used_kb > 0);

    // 4. Fork while pages are on disk swap; child verifies checksums.
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        for (size_t i = 0; i < npages; i++) {
            if (checksum_page(buf + i * PAGE_SZ) != sums[i]) {
                _exit(3);
            }
        }
        _exit(0);
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    // 5. swapoff brings all disk-swapped pages back cleanly.
    CHECK(syscall(SYS_swapoff, SWAP_FILE) == 0);
    CHECK(read_kv("/proc/meminfo", "SwapTotal") == 0);
    for (size_t i = 0; i < npages; i++) {
        CHECK(checksum_page(buf + i * PAGE_SZ) == sums[i]);
    }

    CHECK(munmap(buf, bytes) == 0);
    free(sums);
    unlink(SWAP_FILE);
    return 0;
}

// A swap area holds committed pages too, so turning one on must raise the commitment limit:
// map 8 MiB at a time until mmap gives up, with and without a swap area, and compare.
#define COMMIT_CHUNK (8UL * 1024UL * 1024UL)
#define COMMIT_SLOTS 192

static size_t commit_chunks(void **slots, size_t max)
{
    size_t n = 0;
    while (n < max) {
        void *p = mmap(NULL, COMMIT_CHUNK, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            break;
        }
        slots[n++] = p;
    }
    return n;
}

static int test_commit_counts_swap(void)
{
    static void *slots[COMMIT_SLOTS];
    size_t before = commit_chunks(slots, COMMIT_SLOTS);
    for (size_t i = 0; i < before; i++) {
        CHECK(munmap(slots[i], COMMIT_CHUNK) == 0);
    }
    // The limit has to be what stops it, not the array.
    CHECK(before > 0 && before < COMMIT_SLOTS);

    unlink(SWAP_FILE);
    int fd = open(SWAP_FILE, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    static uint8_t zero[64 * 1024];
    memset(zero, 0, sizeof(zero));
    for (size_t i = 0; i < (32UL * 1024UL * 1024UL) / sizeof(zero); i++) {
        CHECK(write(fd, zero, sizeof(zero)) == (ssize_t)sizeof(zero));
    }
    close(fd);
    CHECK(syscall(SYS_swapon, SWAP_FILE, 0) == 0);

    size_t after = commit_chunks(slots, COMMIT_SLOTS);
    for (size_t i = 0; i < after; i++) {
        CHECK(munmap(slots[i], COMMIT_CHUNK) == 0);
    }
    printf("swap_test: commit %zu -> %zu chunks of 8 MiB with 32 MiB of swap\n", before, after);
    CHECK(syscall(SYS_swapoff, SWAP_FILE) == 0);
    unlink(SWAP_FILE);
    CHECK(after >= before + 3);
    return 0;
}

static int test_huge_split_reclaim(void)
{
    const size_t bytes = 4UL * 1024UL * 1024UL;
    uint8_t *raw = mmap(NULL, bytes + 2UL * 1024UL * 1024UL, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(raw != MAP_FAILED);
    uintptr_t aligned = ((uintptr_t)raw + 2UL * 1024UL * 1024UL - 1UL) & ~(2UL * 1024UL * 1024UL - 1UL);
    uint8_t *buf = (uint8_t *)aligned;
    for (size_t i = 0; i < bytes / PAGE_SZ; i++) {
        fill_compressible_page(buf + i * PAGE_SZ, (uint32_t)(20000 + i));
    }
    CHECK(write_cmd("reclaim 2048\n") == 0);
    for (size_t i = 0; i < bytes / PAGE_SZ; i++) {
        CHECK(check_compressible_page(buf + i * PAGE_SZ, (uint32_t)(20000 + i)) == 0);
    }
    CHECK(munmap(raw, bytes + 2UL * 1024UL * 1024UL) == 0);
    return 0;
}

// Optional A/B probe. Global counters also include other processes, so
// report the measured refault count rather than asserting a timing limit.
static int test_refault(void)
{
    const size_t hot = 128, pages = 768;
    uint8_t *buf = mmap(NULL, pages * PAGE_SZ, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(buf != MAP_FAILED);
    CHECK(madvise(buf, pages * PAGE_SZ, MADV_NOHUGEPAGE) == 0);
    for (size_t i = 0; i < hot; i++) fill_compressible_page(buf + i * PAGE_SZ, i);
    CHECK(write_cmd("reclaim 2048\n") == 0);
    for (size_t i = hot; i < pages; i++) fill_compressible_page(buf + i * PAGE_SZ, i);
    long warm = read_kv("/proc/vos/mm", "zpool_decompresses");
    for (size_t i = 0; i < hot; i++) CHECK(check_compressible_page(buf + i * PAGE_SZ, i) == 0);
    long restored = read_kv("/proc/vos/mm", "zpool_decompresses") - warm;
    CHECK(restored >= (long)hot);
    long skipped = read_kv("/proc/vos/mm", "anon_skipped");
    long scanned = read_kv("/proc/vos/mm", "anon_scanned");
    long freed = read_kv("/proc/vos/mm", "anon_freed");
    CHECK(write_cmd("reclaim 256\n") == 0);
    long before = read_kv("/proc/vos/mm", "zpool_decompresses");
    for (size_t i = 0; i < hot; i++) CHECK(check_compressible_page(buf + i * PAGE_SZ, i) == 0);
    long again = read_kv("/proc/vos/mm", "zpool_decompresses") - before;
    printf("refault: restored=%ld reread=%ld skipped=%ld probes=%ld freed=%ld\n",
           restored, again, read_kv("/proc/vos/mm", "anon_skipped") - skipped,
           read_kv("/proc/vos/mm", "anon_scanned") - scanned,
           read_kv("/proc/vos/mm", "anon_freed") - freed);
    for (size_t i = hot; i < pages; i++) CHECK(check_compressible_page(buf + i * PAGE_SZ, i) == 0);
    CHECK(munmap(buf, pages * PAGE_SZ) == 0);
    puts("[TEST] refault: PASS");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "refault") == 0) return test_refault();
    if (test_zero_pages() != 0 || test_zpool_basic() != 0) {
        return 1;
    }
    if (test_fork_mprotect_munmap() != 0) {
        return 1;
    }
    if (test_disk_swap() != 0) {
        unlink(SWAP_FILE);
        unlink(BAD_SWAP);
        return 1;
    }
    if (test_commit_counts_swap() != 0) {
        unlink(SWAP_FILE);
        return 1;
    }
    if (test_huge_split_reclaim() != 0) {
        return 1;
    }
    printf("[TEST] swap_test: PASS\n");
    return 0;
}
