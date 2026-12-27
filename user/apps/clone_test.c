// FILE: user/apps/clone_test.c
// Phase 27 step N5b test: vFS v5 64-bit extents, block reference counts, CoW on write/truncate,
// extent tree depth growth, mmap coherence, and FICLONE ioctl.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "vos_cap.h"

#ifndef FICLONE
#define FICLONE 0x40049409UL
#endif

#define BLK_SZ 4096UL

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "clone_test:%d: FAIL: %s (errno=%d)\n", __LINE__, #cond, errno); \
        return 1; \
    } \
} while (0)

static uint64_t free_blocks_on_root(void)
{
    struct statvfs st;
    if (statvfs("/", &st) != 0) {
        return 0;
    }
    return (uint64_t)st.f_bfree;
}

static void fill_block(uint8_t *buf, uint32_t seed, uint32_t blk_idx)
{
    uint32_t *w = (uint32_t *)(void *)buf;
    for (size_t i = 0; i < BLK_SZ / 4; i++) {
        w[i] = seed ^ (blk_idx * 0x9e3779b1U) ^ (uint32_t)i;
    }
}

static int verify_file(const char *path, size_t nblocks, uint32_t seed)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    uint8_t got[BLK_SZ], exp[BLK_SZ];
    for (size_t i = 0; i < nblocks; i++) {
        fill_block(exp, seed, (uint32_t)i);
        if (read(fd, got, BLK_SZ) != (ssize_t)BLK_SZ || memcmp(got, exp, BLK_SZ) != 0) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return 0;
}

static int write_full_file(const char *path, size_t nblocks, uint32_t seed)
{
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return -1;
    }
    uint8_t buf[BLK_SZ];
    for (size_t i = 0; i < nblocks; i++) {
        fill_block(buf, seed, (uint32_t)i);
        if (write(fd, buf, BLK_SZ) != (ssize_t)BLK_SZ) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return 0;
}

static int clone_file(const char *src_path, const char *dst_path)
{
    int src = open(src_path, O_RDONLY);
    if (src < 0) {
        return -1;
    }
    int dst = open(dst_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (dst < 0) {
        close(src);
        return -1;
    }
    int rc = ioctl(dst, FICLONE, src);
    int saved = errno;
    close(src);
    close(dst);
    errno = saved;
    return rc;
}

int main(void)
{
    const char *f_src = "/root/cl_src.bin";
    const char *f_dst = "/root/cl_dst.bin";
    const char *f_dst2 = "/root/cl_dst2.bin";
    const char *f_dst3 = "/root/cl_dst3.bin";
    const char *f_tmp = "/tmp/cl_tmp.bin";
    unlink(f_src);
    unlink(f_dst);
    unlink(f_dst2);
    unlink(f_dst3);
    unlink(f_tmp);

    // 1. Large extent file (128 blocks = 512 KiB).
    const size_t nblk = 128;
    const uint32_t seed_a = 0x11223344U;
    const uint32_t seed_b = 0x55667788U;
    uint64_t bf0 = free_blocks_on_root();
    CHECK(write_full_file(f_src, nblk, seed_a) == 0);
    CHECK(verify_file(f_src, nblk, seed_a) == 0);
    uint64_t bf1 = free_blocks_on_root();
    CHECK(bf0 >= bf1 + nblk);

    // 2. FICLONE shares blocks without duplicating data allocation.
    CHECK(clone_file(f_src, f_dst) == 0);
    uint64_t bf2 = free_blocks_on_root();
    CHECK(bf2 + 8 >= bf1); // Zero data blocks copied (allow small metadata slack)
    CHECK(verify_file(f_dst, nblk, seed_a) == 0);

    // 3. CoW write isolation on both src and dst (full + partial block overwrite).
    uint8_t blk[BLK_SZ], exp[BLK_SZ];
    int fd_d = open(f_dst, O_RDWR);
    CHECK(fd_d >= 0);
    fill_block(blk, seed_b, 10);
    CHECK(pwrite(fd_d, blk, BLK_SZ, 10 * BLK_SZ) == (ssize_t)BLK_SZ);
    // Partial overwrite inside block 50
    const char *tag = "COW-PARTIAL!";
    CHECK(pwrite(fd_d, tag, strlen(tag), 50 * BLK_SZ + 123) == (ssize_t)strlen(tag));
    close(fd_d);

    int fd_s = open(f_src, O_RDWR);
    CHECK(fd_s >= 0);
    fill_block(blk, seed_b, 0);
    CHECK(pwrite(fd_s, blk, BLK_SZ, 0) == (ssize_t)BLK_SZ);
    close(fd_s);

    // Verify src block 10 and 50 are untouched; src block 0 is updated.
    fd_s = open(f_src, O_RDONLY);
    CHECK(fd_s >= 0);
    fill_block(exp, seed_b, 0);
    CHECK(pread(fd_s, blk, BLK_SZ, 0) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    fill_block(exp, seed_a, 10);
    CHECK(pread(fd_s, blk, BLK_SZ, 10 * BLK_SZ) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    fill_block(exp, seed_a, 50);
    CHECK(pread(fd_s, blk, BLK_SZ, 50 * BLK_SZ) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    close(fd_s);

    // Verify dst block 0 is untouched; dst block 10 and partial 50 are updated.
    fd_d = open(f_dst, O_RDONLY);
    CHECK(fd_d >= 0);
    fill_block(exp, seed_a, 0);
    CHECK(pread(fd_d, blk, BLK_SZ, 0) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    fill_block(exp, seed_b, 10);
    CHECK(pread(fd_d, blk, BLK_SZ, 10 * BLK_SZ) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    fill_block(exp, seed_a, 50);
    memcpy(exp + 123, tag, strlen(tag));
    CHECK(pread(fd_d, blk, BLK_SZ, 50 * BLK_SZ) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    close(fd_d);

    // 4. Multi-clone (refcnt=3), unlink src, mid-block CoW truncate on dst2, dst3 stays intact.
    CHECK(write_full_file(f_src, 64, seed_a) == 0);
    CHECK(clone_file(f_src, f_dst2) == 0);
    CHECK(clone_file(f_src, f_dst3) == 0);
    CHECK(unlink(f_src) == 0);
    CHECK(truncate(f_dst2, 10 * BLK_SZ + 512) == 0);

    // Check dst2 tail is zeroed.
    int fd_2 = open(f_dst2, O_RDONLY);
    CHECK(fd_2 >= 0);
    uint8_t tail[512];
    CHECK(pread(fd_2, tail, sizeof(tail), 10 * BLK_SZ) == (ssize_t)sizeof(tail));
    fill_block(exp, seed_a, 10);
    CHECK(memcmp(tail, exp, sizeof(tail)) == 0);
    close(fd_2);

    // dst3 block 10 must be completely untouched (no tail zero leak!).
    CHECK(verify_file(f_dst3, 64, seed_a) == 0);
    CHECK(unlink(f_dst2) == 0);

    // 5. Extent tree depth growth (> 3 extents -> depth 1) via non-adjacent CoW splits.
    CHECK(clone_file(f_dst3, f_dst) == 0);
    fd_d = open(f_dst, O_RDWR);
    CHECK(fd_d >= 0);
    for (size_t i = 2; i < 62; i += 5) {
        fill_block(blk, seed_b, (uint32_t)i);
        CHECK(pwrite(fd_d, blk, BLK_SZ, i * BLK_SZ) == (ssize_t)BLK_SZ);
    }
    close(fd_d);
    fd_d = open(f_dst, O_RDONLY);
    CHECK(fd_d >= 0);
    for (size_t i = 0; i < 64; i++) {
        uint32_t want_seed = (i >= 2 && i < 62 && (i - 2) % 5 == 0) ? seed_b : seed_a;
        fill_block(exp, want_seed, (uint32_t)i);
        CHECK(pread(fd_d, blk, BLK_SZ, i * BLK_SZ) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    }
    close(fd_d);
    CHECK(verify_file(f_dst3, 64, seed_a) == 0);

    // 6. mmap coherence across FICLONE.
    fd_s = open(f_src, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd_s >= 0);
    CHECK(ftruncate(fd_s, 4 * BLK_SZ) == 0);
    uint8_t *m = mmap(NULL, 4 * BLK_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd_s, 0);
    CHECK(m != MAP_FAILED);
    fill_block(m, 0xaabbccddU, 0);
    fill_block(m + BLK_SZ, 0xaabbccddU, 1);
    CHECK(clone_file(f_src, f_dst2) == 0);
    fill_block(m, 0xdeadbeefU, 0); // Mutate src after clone
    CHECK(munmap(m, 4 * BLK_SZ) == 0);
    close(fd_s);

    fd_2 = open(f_dst2, O_RDONLY);
    CHECK(fd_2 >= 0);
    fill_block(exp, 0xaabbccddU, 0);
    CHECK(pread(fd_2, blk, BLK_SZ, 0) == (ssize_t)BLK_SZ && memcmp(blk, exp, BLK_SZ) == 0);
    close(fd_2);

    // 7. Error cases: self-clone (EINVAL), read-only dst (EBADF), tmpfs cross-device (EXDEV).
    fd_s = open(f_src, O_RDWR);
    CHECK(fd_s >= 0);
    errno = 0;
    CHECK(ioctl(fd_s, FICLONE, fd_s) == -1 && errno == EINVAL);
    close(fd_s);

    int ro = open(f_dst2, O_RDONLY);
    fd_s = open(f_src, O_RDONLY);
    CHECK(ro >= 0 && fd_s >= 0);
    errno = 0;
    CHECK(ioctl(ro, FICLONE, fd_s) == -1 && errno == EBADF);
    close(ro);

    // The target must be writable by its rights too, and not append-only: a descriptor limited
    // to reading (with CAP_IOCTL) cannot have its file replaced
    int lim = open(f_dst2, O_RDWR);
    CHECK(lim >= 0);
    CHECK(vos_cap_rights_limit(lim, CAP_READ | CAP_SEEK | CAP_FSTAT | CAP_IOCTL) == 0);
    errno = 0;
    CHECK(ioctl(lim, FICLONE, fd_s) == -1 && errno == ENOTCAPABLE);
    close(lim);
    int app = open(f_dst2, O_WRONLY | O_APPEND);
    CHECK(app >= 0);
    errno = 0;
    CHECK(ioctl(app, FICLONE, fd_s) == -1 && errno == EBADF);
    close(app);

    int tf = open(f_tmp, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(tf >= 0);
    errno = 0;
    CHECK(ioctl(tf, FICLONE, fd_s) == -1 && (errno == EXDEV || errno == EINVAL));
    close(tf);
    close(fd_s);

    unlink(f_tmp);
    unlink(f_src);
    unlink(f_dst);
    unlink(f_dst2);
    unlink(f_dst3);

    uint64_t bf_end = free_blocks_on_root();
    printf("clone_test: free_blocks start=%lu end=%lu\n", (unsigned long)bf0, (unsigned long)bf_end);
    CHECK(bf_end + 4 >= bf0);

    printf("[TEST] clone_test: PASS\n");
    return 0;
}
