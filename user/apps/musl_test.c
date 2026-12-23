// FILE: user/apps/musl_test.c
// First standard C userland application statically linked against RV64 musl libc

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

    printf("[TEST] musl: PASS (fp=%s, ts=%lld.%09ld)\n",
           fbuf, (long long)ts.tv_sec, ts.tv_nsec);
    return 0;
}
