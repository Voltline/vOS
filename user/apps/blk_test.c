// FILE: user/apps/blk_test.c
// Verification test for async interrupt-driven virtio-blk and the block layer

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct blk_stats {
    uint64_t irq_mode;
    uint64_t has_flush;
    uint64_t queue_size;
    uint64_t max_inflight;
    uint64_t requests;
    uint64_t read_sectors;
    uint64_t write_sectors;
    uint64_t irqs;
    uint64_t flushes;
    uint64_t ra_hits;
    uint64_t ra_misses;
    uint64_t ra_submitted;
    uint64_t merged_bios;
    uint64_t merged_blocks;
};

static int read_blk_stats(struct blk_stats *st)
{
    memset(st, 0, sizeof(*st));
    int fd = open("/proc/vos/blk", O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "blk_test: open /proc/vos/blk failed: %s\n", strerror(errno));
        return -1;
    }
    char buf[2048];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        fprintf(stderr, "blk_test: read /proc/vos/blk failed\n");
        return -1;
    }
    buf[n] = '\0';

    char *line = buf;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            uint64_t v = strtoull(eq + 1, NULL, 10);
            if (strcmp(line, "irq_mode") == 0) st->irq_mode = v;
            else if (strcmp(line, "has_flush") == 0) st->has_flush = v;
            else if (strcmp(line, "queue_size") == 0) st->queue_size = v;
            else if (strcmp(line, "max_inflight") == 0) st->max_inflight = v;
            else if (strcmp(line, "requests") == 0) st->requests = v;
            else if (strcmp(line, "read_sectors") == 0) st->read_sectors = v;
            else if (strcmp(line, "write_sectors") == 0) st->write_sectors = v;
            else if (strcmp(line, "irqs") == 0) st->irqs = v;
            else if (strcmp(line, "flushes") == 0) st->flushes = v;
            else if (strcmp(line, "ra_hits") == 0) st->ra_hits = v;
            else if (strcmp(line, "ra_misses") == 0) st->ra_misses = v;
            else if (strcmp(line, "ra_submitted") == 0) st->ra_submitted = v;
            else if (strcmp(line, "merged_bios") == 0) st->merged_bios = v;
            else if (strcmp(line, "merged_blocks") == 0) st->merged_blocks = v;
        }
        if (!nl) {
            break;
        }
        line = nl + 1;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n <= 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n <= 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static void fill_pattern(uint8_t *buf, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)((seed * 37U + i * 13U + (i >> 8)) & 0xffU);
    }
}

struct thread_arg {
    int id;
    int err;
};

static void *worker_fn(void *arg)
{
    struct thread_arg *ta = (struct thread_arg *)arg;
    const size_t size = 32 * 1024;
    char path[64];
    snprintf(path, sizeof(path), "/root/.blk_test_t%d", ta->id);

    uint8_t *wbuf = (uint8_t *)malloc(size);
    uint8_t *rbuf = (uint8_t *)malloc(size);
    if (!wbuf || !rbuf) {
        free(wbuf);
        free(rbuf);
        ta->err = 1;
        return NULL;
    }
    fill_pattern(wbuf, size, (uint8_t)(ta->id + 11));

    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) {
        fprintf(stderr, "blk_test: thread %d open failed: %s\n", ta->id, strerror(errno));
        ta->err = 2;
        goto out;
    }
    if (write_all(fd, wbuf, size) != 0 || fsync(fd) != 0) {
        fprintf(stderr, "blk_test: thread %d write/fsync failed: %s\n", ta->id, strerror(errno));
        close(fd);
        ta->err = 3;
        goto out;
    }
    if (lseek(fd, 0, SEEK_SET) != 0 || read_all(fd, rbuf, size) != 0) {
        fprintf(stderr, "blk_test: thread %d read failed: %s\n", ta->id, strerror(errno));
        close(fd);
        ta->err = 4;
        goto out;
    }
    close(fd);

    if (memcmp(wbuf, rbuf, size) != 0) {
        fprintf(stderr, "blk_test: thread %d data mismatch\n", ta->id);
        ta->err = 5;
        goto out;
    }
    unlink(path);

out:
    free(wbuf);
    free(rbuf);
    return NULL;
}

int main(void)
{
    struct blk_stats before, after;
    if (read_blk_stats(&before) != 0) {
        return 1;
    }
    if (before.irq_mode != 1) {
        fprintf(stderr, "blk_test: expected irq_mode=1, got %llu\n",
                (unsigned long long)before.irq_mode);
        return 1;
    }
    if (before.queue_size < 64) {
        fprintf(stderr, "blk_test: expected queue_size>=64, got %llu\n",
                (unsigned long long)before.queue_size);
        return 1;
    }

    // 1. 256 KiB sequential write + fsync + read-back verify on persistent disk.
    const size_t seq_size = 256 * 1024;
    const char *seq_path = "/root/.blk_test_seq";
    uint8_t *wbuf = (uint8_t *)malloc(seq_size);
    uint8_t *rbuf = (uint8_t *)malloc(seq_size);
    if (!wbuf || !rbuf) {
        fprintf(stderr, "blk_test: OOM\n");
        free(wbuf);
        free(rbuf);
        return 1;
    }
    fill_pattern(wbuf, seq_size, 0x5a);

    int fd = open(seq_path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) {
        fprintf(stderr, "blk_test: open %s failed: %s\n", seq_path, strerror(errno));
        free(wbuf);
        free(rbuf);
        return 1;
    }
    if (write_all(fd, wbuf, seq_size) != 0 || fsync(fd) != 0) {
        fprintf(stderr, "blk_test: seq write/fsync failed: %s\n", strerror(errno));
        close(fd);
        free(wbuf);
        free(rbuf);
        return 1;
    }
    if (lseek(fd, 0, SEEK_SET) != 0 || read_all(fd, rbuf, seq_size) != 0) {
        fprintf(stderr, "blk_test: seq read failed: %s\n", strerror(errno));
        close(fd);
        free(wbuf);
        free(rbuf);
        return 1;
    }
    close(fd);
    if (memcmp(wbuf, rbuf, seq_size) != 0) {
        fprintf(stderr, "blk_test: seq data mismatch\n");
        free(wbuf);
        free(rbuf);
        return 1;
    }
    unlink(seq_path);
    free(wbuf);
    free(rbuf);

    // 2. 4-thread concurrent 32 KiB file write + fsync + read-back verify.
    pthread_t threads[4];
    struct thread_arg args[4];
    for (int i = 0; i < 4; i++) {
        args[i].id = i;
        args[i].err = 0;
        if (pthread_create(&threads[i], NULL, worker_fn, &args[i]) != 0) {
            fprintf(stderr, "blk_test: pthread_create %d failed\n", i);
            return 1;
        }
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
        if (args[i].err != 0) {
            return 1;
        }
    }

    // 3. Sequential read of /bin/busybox to exercise read-ahead.
    int bfd = open("/bin/busybox", O_RDONLY);
    if (bfd < 0) {
        fprintf(stderr, "blk_test: open /bin/busybox failed: %s\n", strerror(errno));
        return 1;
    }
    uint8_t chunk[4096];
    size_t bb_total = 0;
    for (;;) {
        ssize_t n = read(bfd, chunk, sizeof(chunk));
        if (n < 0) {
            fprintf(stderr, "blk_test: read /bin/busybox failed: %s\n", strerror(errno));
            close(bfd);
            return 1;
        }
        if (n == 0) {
            break;
        }
        bb_total += (size_t)n;
    }
    close(bfd);
    if (bb_total < 64 * 1024) {
        fprintf(stderr, "blk_test: /bin/busybox unexpectedly small: %zu\n", bb_total);
        return 1;
    }

    if (read_blk_stats(&after) != 0) {
        return 1;
    }
    if (after.irqs <= before.irqs) {
        fprintf(stderr, "blk_test: irqs did not increase (%llu -> %llu)\n",
                (unsigned long long)before.irqs, (unsigned long long)after.irqs);
        return 1;
    }
    if (after.requests <= before.requests) {
        fprintf(stderr, "blk_test: requests did not increase (%llu -> %llu)\n",
                (unsigned long long)before.requests, (unsigned long long)after.requests);
        return 1;
    }
    if (after.has_flush && after.flushes <= before.flushes) {
        fprintf(stderr, "blk_test: flushes did not increase (%llu -> %llu)\n",
                (unsigned long long)before.flushes, (unsigned long long)after.flushes);
        return 1;
    }
    if (after.ra_hits == 0) {
        fprintf(stderr, "blk_test: expected ra_hits > 0\n");
        return 1;
    }
    if (after.merged_blocks == 0) {
        fprintf(stderr, "blk_test: expected merged_blocks > 0\n");
        return 1;
    }

    printf("[TEST] blk_test: PASS (q=%llu irqs=%llu reqs=%llu flushes=%llu max_inf=%llu ra_hits=%llu merged_blks=%llu)\n",
           (unsigned long long)after.queue_size,
           (unsigned long long)(after.irqs - before.irqs),
           (unsigned long long)(after.requests - before.requests),
           (unsigned long long)(after.flushes - before.flushes),
           (unsigned long long)after.max_inflight,
           (unsigned long long)after.ra_hits,
           (unsigned long long)after.merged_blocks);
    return 0;
}
