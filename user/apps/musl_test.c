// FILE: user/apps/musl_test.c
// First standard C userland application statically linked against RV64 musl libc

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    printf("[MUSL] hello from musl libc! pid=%d argc=%d argv0=%s",
           getpid(), argc, (argc > 0 && argv[0]) ? argv[0] : "(null)");
    for (int i = 1; i < argc; i++) {
        printf(" argv%d=%s", i, argv[i]);
    }
    const char *tv = getenv("TEST_VAR");
    if (tv) {
        printf(" env:TEST_VAR=%s", tv);
    }
    printf("\n");

    // 1. Verify uname()
    struct utsname uts;
    if (uname(&uts) != 0) {
        fprintf(stderr, "[TEST] musl: FAIL (uname)\n");
        return 1;
    }
    printf("[MUSL] uname: %s %s (%s)\n", uts.sysname, uts.release, uts.machine);

    // 2. Verify mallocng / realloc / free
    size_t count = 64;
    int *arr = (int *)malloc(count * sizeof(int));
    if (!arr) {
        fprintf(stderr, "[TEST] musl: FAIL (malloc)\n");
        return 2;
    }
    for (size_t i = 0; i < count; i++) {
        arr[i] = (int)(i * 3 + 1);
    }
    arr = (int *)realloc(arr, count * 2 * sizeof(int));
    if (!arr || arr[0] != 1 || arr[63] != 190) {
        fprintf(stderr, "[TEST] musl: FAIL (realloc)\n");
        return 3;
    }
    free(arr);

    // 3. Verify stdio file I/O (fopen / fprintf / fseek / fread / fclose) on tmpfs
    const char *path = "/tmp/musl_io.txt";
    FILE *fp = fopen(path, "w+");
    if (!fp) {
        fprintf(stderr, "[TEST] musl: FAIL (fopen)\n");
        return 4;
    }
    fprintf(fp, "vOS+musl=%d", 42);
    fflush(fp);
    fseek(fp, 0, SEEK_SET);

    char buf[64];
    memset(buf, 0, sizeof(buf));
    size_t nread = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (nread != 11 || strcmp(buf, "vOS+musl=42") != 0) {
        fprintf(stderr, "[TEST] musl: FAIL (fread got='%s' n=%zu)\n", buf, nread);
        return 5;
    }

    // 4. Verify hardware FPU (rv64gc / lp64d) + snprintf formatting
    volatile double a = 3.5;
    volatile double b = 2.0;
    double c = a * b + 0.25;
    char fbuf[32];
    snprintf(fbuf, sizeof(fbuf), "%.2f", c);
    if (strcmp(fbuf, "7.25") != 0) {
        fprintf(stderr, "[TEST] musl: FAIL (fp got='%s')\n", fbuf);
        return 6;
    }

    // 5. Verify clock_gettime via musl
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "[TEST] musl: FAIL (clock_gettime)\n");
        return 7;
    }

    // 6. Verify POSIX FS semantics (mkdir, O_EXCL, multi-block ftruncate, rename, ENOTEMPTY, unlink/rmdir)
    const char *dirs[2] = {"/tmp/fs_selftest", "/home/fs_selftest"};
    for (int d = 0; d < 2; d++) {
        const char *base = dirs[d];
        char f1[128], f2[128];
        snprintf(f1, sizeof(f1), "%s/a.bin", base);
        snprintf(f2, sizeof(f2), "%s/b.bin", base);

        if (mkdir(base, 0755) != 0) {
            fprintf(stderr, "[TEST] musl: FAIL (mkdir %s errno=%d)\n", base, errno);
            return 8;
        }

        int fd = open(f1, O_RDWR | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            fprintf(stderr, "[TEST] musl: FAIL (open O_EXCL %s errno=%d)\n", f1, errno);
            return 9;
        }
        // Second O_CREAT|O_EXCL must fail with EEXIST
        if (open(f1, O_RDWR | O_CREAT | O_EXCL, 0644) >= 0 || errno != EEXIST) {
            fprintf(stderr, "[TEST] musl: FAIL (O_EXCL dup %s errno=%d)\n", f1, errno);
            close(fd);
            return 10;
        }

        // Non-empty rmdir must fail with ENOTEMPTY
        if (rmdir(base) == 0 || errno != ENOTEMPTY) {
            fprintf(stderr, "[TEST] musl: FAIL (rmdir nonempty %s errno=%d)\n", base, errno);
            close(fd);
            return 11;
        }

        // Write 6000 bytes (crosses 4 KiB block boundary on vFS v1)
        char big[6000];
        memset(big, 'Z', sizeof(big));
        memcpy(big, "0123456789", 10);
        if (write(fd, big, sizeof(big)) != (ssize_t)sizeof(big)) {
            fprintf(stderr, "[TEST] musl: FAIL (write 6000 %s)\n", f1);
            close(fd);
            return 12;
        }

        // Shrink via ftruncate to 10 bytes, then extend to 32 bytes and verify zero-fill
        if (ftruncate(fd, 10) != 0 || ftruncate(fd, 32) != 0) {
            fprintf(stderr, "[TEST] musl: FAIL (ftruncate %s errno=%d)\n", f1, errno);
            close(fd);
            return 13;
        }

        struct stat st;
        if (stat(f1, &st) != 0 || st.st_size != 32) {
            fprintf(stderr, "[TEST] musl: FAIL (stat size %s got=%ld)\n", f1, (long)st.st_size);
            close(fd);
            return 14;
        }

        char check[32];
        memset(check, 0x55, sizeof(check));
        if (lseek(fd, 0, SEEK_SET) != 0 || read(fd, check, sizeof(check)) != 32) {
            fprintf(stderr, "[TEST] musl: FAIL (read after ftruncate %s)\n", f1);
            close(fd);
            return 15;
        }
        close(fd);

        if (memcmp(check, "0123456789", 10) != 0) {
            fprintf(stderr, "[TEST] musl: FAIL (prefix mismatch %s)\n", f1);
            return 16;
        }
        for (int i = 10; i < 32; i++) {
            if (check[i] != 0) {
                fprintf(stderr, "[TEST] musl: FAIL (tail not zeroed at %d in %s)\n", i, f1);
                return 17;
            }
        }

        if (rename(f1, f2) != 0 || stat(f1, &st) == 0 || stat(f2, &st) != 0) {
            fprintf(stderr, "[TEST] musl: FAIL (rename %s -> %s)\n", f1, f2);
            return 18;
        }
        if (unlink(f2) != 0 || rmdir(base) != 0) {
            fprintf(stderr, "[TEST] musl: FAIL (cleanup %s errno=%d)\n", base, errno);
            return 19;
        }
    }

    printf("[TEST] musl: PASS (fp=%s, ts=%lld.%09ld)\n",
           fbuf, (long long)ts.tv_sec, ts.tv_nsec);
    return 0;
}
