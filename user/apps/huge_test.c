// FILE: user/apps/huge_test.c
// Smoke test for Phase 24 step 9: 2 MiB huge pages (kernel direct map, user anonymous,
// partial mprotect split, fork COW split, partial madvise(MADV_DONTNEED), and zero leak).

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE_SIZE      4096UL
#define HUGE_PAGE_SIZE (2UL * 1024 * 1024)

struct mm_stats {
    uint64_t kernel_huge_pages;
    uint64_t user_huge_active;
    uint64_t user_huge_anon_faults;
    uint64_t user_huge_dev_faults;
    uint64_t user_huge_splits;
};

static int read_mm_stats(struct mm_stats *st)
{
    memset(st, 0, sizeof(*st));
    int fd = open("/proc/vos/mm", O_RDONLY);
    if (fd < 0) {
        perror("open /proc/vos/mm");
        return -1;
    }
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        fprintf(stderr, "huge_test: empty /proc/vos/mm\n");
        return -1;
    }
    buf[n] = '\0';

    char *line = buf;
    while (*line) {
        char key[64];
        unsigned long long val = 0;
        if (sscanf(line, "%63s %llu", key, &val) == 2) {
            if (strcmp(key, "kernel_huge_pages") == 0) {
                st->kernel_huge_pages = (uint64_t)val;
            } else if (strcmp(key, "user_huge_active") == 0) {
                st->user_huge_active = (uint64_t)val;
            } else if (strcmp(key, "user_huge_anon_faults") == 0) {
                st->user_huge_anon_faults = (uint64_t)val;
            } else if (strcmp(key, "user_huge_dev_faults") == 0) {
                st->user_huge_dev_faults = (uint64_t)val;
            } else if (strcmp(key, "user_huge_splits") == 0) {
                st->user_huge_splits = (uint64_t)val;
            }
        }
        char *nl = strchr(line, '\n');
        if (!nl) {
            break;
        }
        line = nl + 1;
    }
    return 0;
}

static uint8_t pattern_byte(size_t page_idx)
{
    return (uint8_t)((page_idx * 17U + 0x3aU) & 0xffU);
}

int main(void)
{
    struct mm_stats s0, s1, s2, s3, s4;
    if (read_mm_stats(&s0) != 0) {
        return 1;
    }

    // 1. Kernel direct map uses 2 MiB huge pages.
    if (s0.kernel_huge_pages < 200) {
        fprintf(stderr, "huge_test: expected kernel_huge_pages >= 200, got %llu\n",
                (unsigned long long)s0.kernel_huge_pages);
        return 1;
    }

    // 2. 4 MiB private anonymous mapping should be 2 MiB-aligned and faulted as 2 huge pages.
    size_t len4 = 2 * HUGE_PAGE_SIZE;
    uint8_t *p = mmap(NULL, len4, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap 4 MiB");
        return 1;
    }
    if (((uintptr_t)p & (HUGE_PAGE_SIZE - 1)) != 0) {
        fprintf(stderr, "huge_test: 4 MiB mmap not 2 MiB aligned: %p\n", (void *)p);
        return 1;
    }

    size_t npages4 = len4 / PAGE_SIZE;
    for (size_t i = 0; i < npages4; i++) {
        p[i * PAGE_SIZE] = pattern_byte(i);
        p[i * PAGE_SIZE + 123] = (uint8_t)(pattern_byte(i) ^ 0x55U);
    }
    if (read_mm_stats(&s1) != 0) {
        return 1;
    }
    if (s1.user_huge_anon_faults - s0.user_huge_anon_faults < 2) {
        fprintf(stderr, "huge_test: expected anon huge faults >= 2, got %llu\n",
                (unsigned long long)(s1.user_huge_anon_faults - s0.user_huge_anon_faults));
        return 1;
    }
    if (s1.user_huge_active - s0.user_huge_active < 2) {
        fprintf(stderr, "huge_test: expected active huge pages delta >= 2, got %llu\n",
                (unsigned long long)(s1.user_huge_active - s0.user_huge_active));
        return 1;
    }
    for (size_t i = 0; i < npages4; i++) {
        if (p[i * PAGE_SIZE] != pattern_byte(i) ||
            p[i * PAGE_SIZE + 123] != (uint8_t)(pattern_byte(i) ^ 0x55U)) {
            fprintf(stderr, "huge_test: data mismatch at page %zu\n", i);
            return 1;
        }
    }

    // 3. Partial mprotect splits the first 2 MiB huge page and preserves contents.
    if (mprotect(p + PAGE_SIZE, PAGE_SIZE, PROT_READ) != 0) {
        perror("mprotect PROT_READ");
        return 1;
    }
    if (read_mm_stats(&s2) != 0) {
        return 1;
    }
    if (s2.user_huge_splits <= s1.user_huge_splits) {
        fprintf(stderr, "huge_test: expected split after partial mprotect (before=%llu after=%llu)\n",
                (unsigned long long)s1.user_huge_splits, (unsigned long long)s2.user_huge_splits);
        return 1;
    }
    if (s2.user_huge_active != s1.user_huge_active - 1) {
        fprintf(stderr, "huge_test: expected active delta -1 after split (before=%llu after=%llu)\n",
                (unsigned long long)s1.user_huge_active, (unsigned long long)s2.user_huge_active);
        return 1;
    }
    for (size_t i = 0; i < npages4; i++) {
        if (p[i * PAGE_SIZE] != pattern_byte(i)) {
            fprintf(stderr, "huge_test: post-mprotect mismatch at page %zu\n", i);
            return 1;
        }
    }
    if (mprotect(p + PAGE_SIZE, PAGE_SIZE, PROT_READ | PROT_WRITE) != 0) {
        perror("mprotect PROT_READ|PROT_WRITE");
        return 1;
    }
    p[PAGE_SIZE] = 0x77U;
    if (p[PAGE_SIZE] != 0x77U) {
        fprintf(stderr, "huge_test: write after restoring PROT_WRITE failed\n");
        return 1;
    }

    // 4. fork() shares the still-huge second 2 MiB region COW; child write splits and isolates.
    uint8_t *second = p + HUGE_PAGE_SIZE;
    uint8_t orig_byte = second[0];
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        if (second[0] != orig_byte) {
            _exit(2);
        }
        second[0] = (uint8_t)(orig_byte ^ 0xffU);
        if (second[0] != (uint8_t)(orig_byte ^ 0xffU)) {
            _exit(3);
        }
        if (second[PAGE_SIZE * 10] != pattern_byte(HUGE_PAGE_SIZE / PAGE_SIZE + 10)) {
            _exit(4);
        }
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "huge_test: child failed (status=0x%x)\n", status);
        return 1;
    }
    if (second[0] != orig_byte) {
        fprintf(stderr, "huge_test: parent page modified by child COW write\n");
        return 1;
    }

    // 5. MADV_HUGEPAGE immediately faults a 2 MiB huge page, and partial MADV_DONTNEED splits it.
    uint8_t *q = mmap(NULL, HUGE_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED) {
        perror("mmap 2 MiB");
        return 1;
    }
    if (madvise(q, HUGE_PAGE_SIZE, MADV_HUGEPAGE) != 0) {
        perror("madvise MADV_HUGEPAGE");
        return 1;
    }
    struct mm_stats s3_before;
    if (read_mm_stats(&s3_before) != 0) {
        return 1;
    }
    q[0] = 0x11U;
    q[PAGE_SIZE] = 0x22U;
    q[2 * PAGE_SIZE] = 0x33U;
    if (read_mm_stats(&s3) != 0) {
        return 1;
    }
    if (s3.user_huge_active != s3_before.user_huge_active + 1) {
        fprintf(stderr, "huge_test: MADV_HUGEPAGE did not allocate huge page (before=%llu after=%llu)\n",
                (unsigned long long)s3_before.user_huge_active, (unsigned long long)s3.user_huge_active);
        return 1;
    }
    if (madvise(q + PAGE_SIZE, PAGE_SIZE, MADV_DONTNEED) != 0) {
        perror("madvise MADV_DONTNEED");
        return 1;
    }
    if (q[0] != 0x11U || q[PAGE_SIZE] != 0 || q[2 * PAGE_SIZE] != 0x33U) {
        fprintf(stderr, "huge_test: madvise mismatch (%02x, %02x, %02x)\n",
                q[0], q[PAGE_SIZE], q[2 * PAGE_SIZE]);
        return 1;
    }

    // 6. Unmap everything and verify zero huge-page leak.
    if (munmap(q, HUGE_PAGE_SIZE) != 0 || munmap(p, len4) != 0) {
        perror("munmap");
        return 1;
    }
    if (read_mm_stats(&s4) != 0) {
        return 1;
    }
    if (s4.user_huge_active != s0.user_huge_active) {
        fprintf(stderr, "huge_test: huge page leak detected (before=%llu after=%llu)\n",
                (unsigned long long)s0.user_huge_active, (unsigned long long)s4.user_huge_active);
        return 1;
    }

    printf("[TEST] huge_test: PASS (khuge=%llu, anon=%llu, splits=%llu)\n",
           (unsigned long long)s4.kernel_huge_pages,
           (unsigned long long)(s4.user_huge_anon_faults - s0.user_huge_anon_faults),
           (unsigned long long)(s4.user_huge_splits - s0.user_huge_splits));
    (void)s3;
    return 0;
}
