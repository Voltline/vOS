// FILE: user/apps/journal_test.c
// Verification and crash-injection harness for the vFS v4 ordered metadata journal

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define JTEST_DIR   "/root/.jtest"
#define COMMITTED   "/root/.jtest/committed"
#define COMMIT_TMP  "/root/.jtest/committed.tmp"
#define JCHECK_DIR  "/root/.jcheck"

#define COMMIT_MAGIC 0x4A434D54U

struct commit_hdr {
    uint32_t magic;
    uint32_t round;
    uint32_t payload_len;
    uint32_t checksum;
};

struct fs_stats {
    uint64_t version;
    uint64_t journal_blocks;
    uint64_t tx_commits;
    uint64_t tx_blocks;
    uint64_t journal_bios;
    uint64_t checkpoints;
    uint64_t replayed_tx;
    uint64_t replayed_blocks;
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t dirty_data;
    uint64_t dirty_meta;
    uint64_t data_flushes;
    uint64_t dcache_hits;
    uint64_t dcache_misses;
    uint64_t dcache_entries;
    uint64_t dcache_invalidations;
};

static uint32_t fnv1a(const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619U;
    }
    return h;
}

static int read_fs_stats(struct fs_stats *st)
{
    memset(st, 0, sizeof(*st));
    int fd = open("/proc/vos/fs", O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "journal_test: open /proc/vos/fs failed: %s\n", strerror(errno));
        return -1;
    }
    char buf[2048];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        fprintf(stderr, "journal_test: read /proc/vos/fs failed\n");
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
            if (strcmp(line, "version") == 0) st->version = v;
            else if (strcmp(line, "journal_blocks") == 0) st->journal_blocks = v;
            else if (strcmp(line, "tx_commits") == 0) st->tx_commits = v;
            else if (strcmp(line, "journal_bios") == 0) st->journal_bios = v;
            else if (strcmp(line, "tx_blocks") == 0) st->tx_blocks = v;
            else if (strcmp(line, "checkpoints") == 0) st->checkpoints = v;
            else if (strcmp(line, "replayed_tx") == 0) st->replayed_tx = v;
            else if (strcmp(line, "replayed_blocks") == 0) st->replayed_blocks = v;
            else if (strcmp(line, "cache_hits") == 0) st->cache_hits = v;
            else if (strcmp(line, "cache_misses") == 0) st->cache_misses = v;
            else if (strcmp(line, "dirty_data") == 0) st->dirty_data = v;
            else if (strcmp(line, "dirty_meta") == 0) st->dirty_meta = v;
            else if (strcmp(line, "data_flushes") == 0) st->data_flushes = v;
            else if (strcmp(line, "dcache_hits") == 0) st->dcache_hits = v;
            else if (strcmp(line, "dcache_misses") == 0) st->dcache_misses = v;
            else if (strcmp(line, "dcache_entries") == 0) st->dcache_entries = v;
            else if (strcmp(line, "dcache_invalidations") == 0) st->dcache_invalidations = v;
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

static void rm_tree(const char *dir)
{
    char path[128];
    for (int i = 0; i < 16; i++) {
        snprintf(path, sizeof(path), "%s/f%d", dir, i);
        unlink(path);
        snprintf(path, sizeof(path), "%s/r%d", dir, i);
        unlink(path);
        snprintf(path, sizeof(path), "%s/d%d/item", dir, i);
        unlink(path);
        snprintf(path, sizeof(path), "%s/d%d", dir, i);
        rmdir(path);
    }
    snprintf(path, sizeof(path), "%s/committed", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/committed.tmp", dir);
    unlink(path);
    rmdir(dir);
}

static int cmd_check(void)
{
    struct fs_stats before, after;
    if (read_fs_stats(&before) != 0) {
        return 1;
    }
    if (before.version != 4 && before.version != 5) {
        fprintf(stderr, "journal_test: expected version=4 or 5, got %llu\n",
                (unsigned long long)before.version);
        return 1;
    }
    if (before.journal_blocks < 8) {
        fprintf(stderr, "journal_test: expected journal_blocks>=8, got %llu\n",
                (unsigned long long)before.journal_blocks);
        return 1;
    }

    rm_tree(JCHECK_DIR);
    if (mkdir(JCHECK_DIR, 0755) != 0) {
        fprintf(stderr, "journal_test: mkdir %s failed: %s\n", JCHECK_DIR, strerror(errno));
        return 1;
    }

    uint8_t buf[8192];
    for (size_t i = 0; i < sizeof(buf); i++) {
        buf[i] = (uint8_t)((i * 29U + 7U) & 0xffU);
    }
    char p1[128], p2[128];
    snprintf(p1, sizeof(p1), "%s/f0", JCHECK_DIR);
    snprintf(p2, sizeof(p2), "%s/r0", JCHECK_DIR);

    int fd = open(p1, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0 || write_all(fd, buf, sizeof(buf)) != 0 || fsync(fd) != 0) {
        fprintf(stderr, "journal_test: write/fsync failed\n");
        if (fd >= 0) close(fd);
        return 1;
    }
    if (ftruncate(fd, 4096) != 0 || fsync(fd) != 0) {
        fprintf(stderr, "journal_test: ftruncate/fsync failed\n");
        close(fd);
        return 1;
    }
    close(fd);

    if (rename(p1, p2) != 0 || unlink(p2) != 0) {
        fprintf(stderr, "journal_test: rename/unlink failed\n");
        return 1;
    }
    sync();
    rmdir(JCHECK_DIR);
    sync();

    if (read_fs_stats(&after) != 0) {
        return 1;
    }
    if (after.tx_commits <= before.tx_commits) {
        fprintf(stderr, "journal_test: tx_commits did not increase (%llu -> %llu)\n",
                (unsigned long long)before.tx_commits, (unsigned long long)after.tx_commits);
        return 1;
    }
    uint64_t bios = after.journal_bios - before.journal_bios;
    uint64_t blocks = after.tx_commits - before.tx_commits + after.tx_blocks - before.tx_blocks;
    if (!bios || bios >= blocks) {
        fprintf(stderr, "journal_test: expected gathered descriptor and payload writes\n");
        return 1;
    }
    printf("journal_test: %llu blocks in %llu requests\n",
           (unsigned long long)blocks, (unsigned long long)bios);
    if (after.checkpoints <= before.checkpoints) {
        fprintf(stderr, "journal_test: checkpoints did not increase (%llu -> %llu)\n",
                (unsigned long long)before.checkpoints, (unsigned long long)after.checkpoints);
        return 1;
    }

    printf("[TEST] journal_test: PASS (v=%llu jblks=%llu commits=%llu blks=%llu cp=%llu hits=%llu)\n",
           (unsigned long long)after.version,
           (unsigned long long)after.journal_blocks,
           (unsigned long long)(after.tx_commits - before.tx_commits),
           (unsigned long long)(after.tx_blocks - before.tx_blocks),
           (unsigned long long)(after.checkpoints - before.checkpoints),
           (unsigned long long)after.cache_hits);
    return 0;
}

static int cmd_churn(void)
{
    mkdir(JTEST_DIR, 0755);
    int dfd = open(JTEST_DIR, O_RDONLY);
    uint8_t payload[12288];
    uint32_t round = 1;

    for (;;) {
        // 1. Atomic update of COMMITTED (temp write + fsync + rename + dir fsync).
        uint32_t len = 2048U + (round % 5U) * 2048U;
        for (uint32_t i = 0; i < len; i++) {
            payload[i] = (uint8_t)((round * 31U + i * 17U) & 0xffU);
        }
        struct commit_hdr hdr = {
            .magic = COMMIT_MAGIC,
            .round = round,
            .payload_len = len,
            .checksum = fnv1a(payload, len),
        };
        int cfd = open(COMMIT_TMP, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (cfd >= 0) {
            write_all(cfd, &hdr, sizeof(hdr));
            write_all(cfd, payload, len);
            fsync(cfd);
            close(cfd);
            rename(COMMIT_TMP, COMMITTED);
            if (dfd >= 0) {
                fsync(dfd);
            }
        }

        // 2. Metadata churn: create, write, rename, truncate, unlink files & subdirs.
        char p1[128], p2[128], d1[128], dfile[128];
        for (int i = 0; i < 6; i++) {
            snprintf(p1, sizeof(p1), "%s/f%d", JTEST_DIR, i);
            snprintf(p2, sizeof(p2), "%s/r%d", JTEST_DIR, i);
            int fd = open(p1, O_CREAT | O_TRUNC | O_WRONLY, 0644);
            if (fd >= 0) {
                write_all(fd, payload, 4096 + (size_t)(i * 512));
                if ((i & 1) == 0) {
                    fsync(fd);
                }
                ftruncate(fd, 2048);
                close(fd);
                rename(p1, p2);
            }
        }
        snprintf(d1, sizeof(d1), "%s/d%u", JTEST_DIR, round % 4U);
        mkdir(d1, 0755);
        snprintf(dfile, sizeof(dfile), "%s/item", d1);
        int sfd = open(dfile, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (sfd >= 0) {
            write_all(sfd, payload, 1024);
            close(sfd);
        }
        for (int i = 0; i < 6; i++) {
            snprintf(p2, sizeof(p2), "%s/r%d", JTEST_DIR, i);
            unlink(p2);
        }
        unlink(dfile);
        rmdir(d1);

        printf("JCHURN %u\n", round);
        fflush(stdout);
        round++;
    }
}

static int cmd_verify(void)
{
    struct fs_stats st;
    if (read_fs_stats(&st) != 0) {
        return 1;
    }

    struct stat sb;
    if (stat(COMMITTED, &sb) == 0) {
        int fd = open(COMMITTED, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "journal_test: open %s failed: %s\n", COMMITTED, strerror(errno));
            return 1;
        }
        struct commit_hdr hdr;
        if (read_all(fd, &hdr, sizeof(hdr)) != 0 || hdr.magic != COMMIT_MAGIC ||
            hdr.payload_len == 0 || hdr.payload_len > 16384 ||
            (size_t)sb.st_size != sizeof(hdr) + hdr.payload_len) {
            fprintf(stderr, "journal_test: corrupt commit header (magic=%x len=%u size=%lld)\n",
                    hdr.magic, hdr.payload_len, (long long)sb.st_size);
            close(fd);
            return 1;
        }
        uint8_t *buf = (uint8_t *)malloc(hdr.payload_len);
        if (!buf || read_all(fd, buf, hdr.payload_len) != 0) {
            fprintf(stderr, "journal_test: truncated commit payload\n");
            free(buf);
            close(fd);
            return 1;
        }
        close(fd);
        uint32_t sum = fnv1a(buf, hdr.payload_len);
        free(buf);
        if (sum != hdr.checksum) {
            fprintf(stderr, "journal_test: commit checksum mismatch (%x != %x)\n",
                    sum, hdr.checksum);
            return 1;
        }
    }

    rm_tree(JTEST_DIR);
    sync();

    printf("[TEST] journal_verify: PASS (replayed_tx=%llu replayed_blocks=%llu)\n",
           (unsigned long long)st.replayed_tx,
           (unsigned long long)st.replayed_blocks);
    return 0;
}

struct conc_arg {
    int id;
    int err;
};

static void *conc_worker(void *arg)
{
    struct conc_arg *ca = (struct conc_arg *)arg;
    const char *shared_paths[3] = {"/etc/hostname", "/bin/busybox", "/usr/vos/bin/journal_test"};
    struct stat st;
    char tmp_path[64], disk_path[64], ddir[64], f1[96], f2[96];
    uint8_t wbuf[8192], rbuf[8192];

    for (size_t i = 0; i < sizeof(wbuf); i++) {
        wbuf[i] = (uint8_t)((ca->id * 41U + i * 19U) & 0xffU);
    }

    // 1. Hammer shared path lookups (ns_lock shared + dcache).
    for (int i = 0; i < 200; i++) {
        if (stat(shared_paths[i % 3], &st) != 0) {
            ca->err = 1;
            return NULL;
        }
    }

    // 2. Parallel tmpfs per-vnode file I/O.
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/.vconc_t%d", ca->id);
    int tfd = open(tmp_path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (tfd < 0 || write_all(tfd, wbuf, sizeof(wbuf)) != 0 ||
        lseek(tfd, 0, SEEK_SET) != 0 || read_all(tfd, rbuf, sizeof(rbuf)) != 0 ||
        memcmp(wbuf, rbuf, sizeof(wbuf)) != 0 || ftruncate(tfd, 2048) != 0) {
        if (tfd >= 0) close(tfd);
        ca->err = 2;
        return NULL;
    }
    close(tfd);
    unlink(tmp_path);

    // 3. Parallel DEV_DISK per-vnode file I/O + fsync.
    snprintf(disk_path, sizeof(disk_path), "/root/.vconc_t%d", ca->id);
    int dfd = open(disk_path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (dfd < 0 || write_all(dfd, wbuf, sizeof(wbuf)) != 0 || fsync(dfd) != 0 ||
        lseek(dfd, 0, SEEK_SET) != 0 || read_all(dfd, rbuf, sizeof(rbuf)) != 0 ||
        memcmp(wbuf, rbuf, sizeof(wbuf)) != 0) {
        if (dfd >= 0) close(dfd);
        ca->err = 3;
        return NULL;
    }
    close(dfd);
    unlink(disk_path);

    // 4. Concurrent namespace mutations (ns_lock write + dcache invalidation + journal).
    snprintf(ddir, sizeof(ddir), "/root/.vconc_d%d", ca->id);
    mkdir(ddir, 0755);
    for (int i = 0; i < 10; i++) {
        snprintf(f1, sizeof(f1), "%s/a%d", ddir, i);
        snprintf(f2, sizeof(f2), "%s/b%d", ddir, i);
        int fd = open(f1, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0 || write_all(fd, wbuf, 512) != 0) {
            if (fd >= 0) close(fd);
            ca->err = 4;
            return NULL;
        }
        close(fd);
        if (rename(f1, f2) != 0 || stat(f2, &st) != 0 || unlink(f2) != 0) {
            ca->err = 5;
            return NULL;
        }
    }
    rmdir(ddir);
    return NULL;
}

static int cmd_conc(void)
{
    struct fs_stats before, after;
    if (read_fs_stats(&before) != 0) {
        return 1;
    }

    pthread_t th[4];
    struct conc_arg args[4];
    for (int i = 0; i < 4; i++) {
        args[i].id = i;
        args[i].err = 0;
        if (pthread_create(&th[i], NULL, conc_worker, &args[i]) != 0) {
            fprintf(stderr, "journal_test: pthread_create failed\n");
            return 1;
        }
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        if (args[i].err != 0) {
            fprintf(stderr, "journal_test: conc worker %d failed with %d\n", i, args[i].err);
            return 1;
        }
    }
    sync();

    if (read_fs_stats(&after) != 0) {
        return 1;
    }
    if (after.dcache_hits <= before.dcache_hits) {
        fprintf(stderr, "journal_test: expected dcache_hits to increase (%llu -> %llu)\n",
                (unsigned long long)before.dcache_hits, (unsigned long long)after.dcache_hits);
        return 1;
    }
    if (after.dcache_invalidations <= before.dcache_invalidations) {
        fprintf(stderr, "journal_test: expected dcache_invalidations to increase (%llu -> %llu)\n",
                (unsigned long long)before.dcache_invalidations,
                (unsigned long long)after.dcache_invalidations);
        return 1;
    }

    printf("[TEST] vfs_conc: PASS (dcache_hits=%llu misses=%llu entries=%llu inv=%llu)\n",
           (unsigned long long)(after.dcache_hits - before.dcache_hits),
           (unsigned long long)(after.dcache_misses - before.dcache_misses),
           (unsigned long long)after.dcache_entries,
           (unsigned long long)(after.dcache_invalidations - before.dcache_invalidations));
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "check";
    if (strcmp(mode, "check") == 0) {
        return cmd_check();
    }
    if (strcmp(mode, "conc") == 0) {
        return cmd_conc();
    }
    if (strcmp(mode, "churn") == 0) {
        return cmd_churn();
    }
    if (strcmp(mode, "verify") == 0) {
        return cmd_verify();
    }
    fprintf(stderr, "usage: journal_test [check|conc|churn|verify]\n");
    return 1;
}
