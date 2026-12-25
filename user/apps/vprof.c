// FILE: user/apps/vprof.c
// Lightweight runtime and VirtIO-GPU flush profiler for vOS (Phase 23 step G2).
// Usage:
//   vprof gpu              Benchmark FBIOPAN_DISPLAY vs VOSFB_FLUSH (full, 64x64, async)
//   vprof <cmd> [args...]  Run a command and print wall/user/sys time and rusage stats

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../include/vos_fb.h"

#define FBIOPAN_DISPLAY 0x4606UL
#define N_SAMPLES 60

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void print_stats(const char *label, uint64_t *samples, int n)
{
    qsort(samples, (size_t)n, sizeof(uint64_t), cmp_u64);
    printf("%-16s min=%llu p50=%llu p95=%llu max=%llu us\n",
           label,
           (unsigned long long)samples[0],
           (unsigned long long)samples[n / 2],
           (unsigned long long)samples[(n * 95) / 100],
           (unsigned long long)samples[n - 1]);
}

static int run_gpu_bench(void)
{
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) {
        perror("vprof: /dev/fb0");
        return 1;
    }
    uint64_t s[N_SAMPLES];
    for (int i = 0; i < N_SAMPLES; i++) {
        uint64_t t0 = now_us();
        if (ioctl(fd, FBIOPAN_DISPLAY, 0) != 0) {
            perror("vprof: FBIOPAN_DISPLAY");
            close(fd);
            return 2;
        }
        s[i] = now_us() - t0;
    }
    print_stats("FBIOPAN_DISPLAY", s, N_SAMPLES);

    struct vosfb_flush fl;
    uint32_t last_seq = 0;
    for (int i = 0; i < N_SAMPLES; i++) {
        memset(&fl, 0, sizeof(fl));
        uint64_t t0 = now_us();
        if (ioctl(fd, VOSFB_FLUSH, &fl) != 0) {
            perror("vprof: VOSFB_FLUSH full");
            close(fd);
            return 2;
        }
        s[i] = now_us() - t0;
        if (fl.seq <= last_seq || fl.completed_seq < fl.seq) {
            fprintf(stderr, "vprof: bad full seq=%u completed=%u prev=%u\n",
                    fl.seq, fl.completed_seq, last_seq);
            close(fd);
            return 3;
        }
        last_seq = fl.seq;
    }
    print_stats("FLUSH_FULL", s, N_SAMPLES);

    for (int i = 0; i < N_SAMPLES; i++) {
        memset(&fl, 0, sizeof(fl));
        fl.x = 32;
        fl.y = 32;
        fl.w = 64;
        fl.h = 64;
        uint64_t t0 = now_us();
        if (ioctl(fd, VOSFB_FLUSH, &fl) != 0) {
            perror("vprof: VOSFB_FLUSH rect");
            close(fd);
            return 2;
        }
        s[i] = now_us() - t0;
        if (fl.seq <= last_seq || fl.completed_seq < fl.seq) {
            fprintf(stderr, "vprof: bad rect seq=%u completed=%u prev=%u\n",
                    fl.seq, fl.completed_seq, last_seq);
            close(fd);
            return 3;
        }
        last_seq = fl.seq;
    }
    print_stats("FLUSH_64x64", s, N_SAMPLES);

    for (int i = 0; i < N_SAMPLES; i++) {
        memset(&fl, 0, sizeof(fl));
        fl.x = 32;
        fl.y = 32;
        fl.w = 64;
        fl.h = 64;
        fl.flags = VOSFB_FLUSH_ASYNC;
        uint64_t t0 = now_us();
        if (ioctl(fd, VOSFB_FLUSH, &fl) != 0) {
            perror("vprof: VOSFB_FLUSH async");
            close(fd);
            return 2;
        }
        s[i] = now_us() - t0;
        if (fl.seq <= last_seq) {
            fprintf(stderr, "vprof: bad async seq=%u prev=%u\n", fl.seq, last_seq);
            close(fd);
            return 3;
        }
        last_seq = fl.seq;
    }
    // Drain the final async flush and verify completion.
    memset(&fl, 0, sizeof(fl));
    fl.x = 0;
    fl.y = 0;
    fl.w = 1;
    fl.h = 1;
    if (ioctl(fd, VOSFB_FLUSH, &fl) != 0 || fl.completed_seq < fl.seq) {
        fprintf(stderr, "vprof: final drain failed\n");
        close(fd);
        return 3;
    }
    print_stats("FLUSH_64x64_AS", s, N_SAMPLES);
    printf("[TEST] vprof gpu: PASS (seq=%u completed=%u)\n", fl.seq, fl.completed_seq);
    close(fd);
    return 0;
}

static int run_cmd(char **argv)
{
    uint64_t t0 = now_us();
    pid_t pid = fork();
    if (pid < 0) {
        perror("vprof: fork");
        return 1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        perror("vprof: execvp");
        _exit(127);
    }
    int status = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    if (wait4(pid, &status, 0, &ru) < 0) {
        perror("vprof: wait4");
        return 1;
    }
    uint64_t wall_us = now_us() - t0;
    uint64_t user_us = (uint64_t)ru.ru_utime.tv_sec * 1000000ULL + (uint64_t)ru.ru_utime.tv_usec;
    uint64_t sys_us = (uint64_t)ru.ru_stime.tv_sec * 1000000ULL + (uint64_t)ru.ru_stime.tv_usec;
    fprintf(stderr,
            "vprof: wall=%.3fms user=%.3fms sys=%.3fms nvcsw=%ld nivcsw=%ld minflt=%ld majflt=%ld maxrss=%ldKB\n",
            (double)wall_us / 1000.0, (double)user_us / 1000.0, (double)sys_us / 1000.0,
            ru.ru_nvcsw, ru.ru_nivcsw, ru.ru_minflt, ru.ru_majflt, ru.ru_maxrss);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vprof gpu | vprof <cmd> [args...]\n");
        return 1;
    }
    if (strcmp(argv[1], "gpu") == 0) {
        return run_gpu_bench();
    }
    return run_cmd(argv + 1);
}
