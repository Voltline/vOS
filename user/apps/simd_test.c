// FILE: user/apps/simd_test.c
// Phase 23 step H1: verify HWCAP, sched_getaffinity/nproc, RVV/NEON context switching
// across threads and fork(), genuine SIGILL delivery, and benchmark 4K-row fill/blend/memcpy.

#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROW_PIXELS 4096
#define ROW_BYTES  (ROW_PIXELS * sizeof(uint32_t))
#define BENCH_ITERS 4096

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int test_hwcap(void)
{
    unsigned long hw = getauxval(AT_HWCAP);
#if defined(__riscv)
    const unsigned long want = (1UL << 21); // V extension
    if ((hw & want) == 0) {
        fprintf(stderr, "simd_test: AT_HWCAP=0x%lx missing RVV bit (0x%lx)\n", hw, want);
        return 1;
    }
    printf("  hwcap: 0x%lx (RVV present)\n", hw);
#elif defined(__aarch64__)
    const unsigned long want = (1UL << 0) | (1UL << 1); // FP | ASIMD
    if ((hw & want) != want) {
        fprintf(stderr, "simd_test: AT_HWCAP=0x%lx missing FP|ASIMD (0x%lx)\n", hw, want);
        return 1;
    }
    printf("  hwcap: 0x%lx (FP+ASIMD present)\n", hw);
#endif
    return 0;
}

static int test_affinity(void)
{
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    if (nproc < 1) {
        fprintf(stderr, "simd_test: invalid _SC_NPROCESSORS_ONLN=%ld\n", nproc);
        return 1;
    }
    cpu_set_t set;
    memset(&set, 0xaa, sizeof(set)); // Verify bytes beyond word 0 are zeroed.
    if (sched_getaffinity(0, sizeof(set), &set) != 0) {
        perror("sched_getaffinity");
        return 1;
    }
    int count = CPU_COUNT(&set);
    if (count != (int)nproc) {
        fprintf(stderr, "simd_test: CPU_COUNT=%d != nproc=%ld\n", count, nproc);
        return 1;
    }
    const uint8_t *raw = (const uint8_t *)&set;
    for (size_t i = 8; i < sizeof(set); i++) {
        if (raw[i] != 0) {
            fprintf(stderr, "simd_test: dirty byte at cpu_set_t[%zu]=0x%02x\n", i, raw[i]);
            return 1;
        }
    }
    printf("  affinity: nproc=%ld CPU_COUNT=%d (upper bytes clean)\n", nproc, count);
    return 0;
}

#if defined(__riscv) && defined(__riscv_v)
static void vec_fill_pattern(uint8_t out[16], uint8_t seed)
{
    for (int i = 0; i < 16; i++) {
        out[i] = (uint8_t)(seed ^ (uint8_t)(i * 17 + 3));
    }
}

static void vec_load_v1(const uint8_t in[16])
{
    __asm__ __volatile__(
        "vsetivli zero, 16, e8, m1, ta, ma\n"
        "vle8.v v1, (%0)\n"
        :: "r"(in) : "memory");
}

static void vec_store_v1(uint8_t out[16])
{
    __asm__ __volatile__(
        "vsetivli zero, 16, e8, m1, ta, ma\n"
        "vse8.v v1, (%0)\n"
        :: "r"(out) : "memory");
}
#elif defined(__aarch64__)
static void vec_fill_pattern(uint8_t out[16], uint8_t seed)
{
    for (int i = 0; i < 16; i++) {
        out[i] = (uint8_t)(seed ^ (uint8_t)(i * 17 + 3));
    }
}

static void vec_load_v1(const uint8_t in[16])
{
    __asm__ __volatile__(
        "ld1 {v1.16b}, [%0]\n"
        :: "r"(in) : "v1", "memory");
}

static void vec_store_v1(uint8_t out[16])
{
    __asm__ __volatile__(
        "st1 {v1.16b}, [%0]\n"
        :: "r"(out) : "memory");
}
#endif

static volatile int g_thread_err = 0;

static void *thread_vec_worker(void *arg)
{
    uint8_t seed = (uint8_t)(uintptr_t)arg;
    uint8_t expect[16], got[16];
    vec_fill_pattern(expect, seed);
    vec_load_v1(expect);

    for (int i = 0; i < 300; i++) {
        sched_yield();
        vec_store_v1(got);
        if (memcmp(expect, got, 16) != 0) {
            fprintf(stderr, "simd_test: thread seed=0x%02x corrupted at iter %d\n", seed, i);
            g_thread_err = 1;
            return NULL;
        }
        // Mutate slightly and reload to exercise dirty state saving.
        expect[0] = (uint8_t)(expect[0] + 1);
        vec_load_v1(expect);
    }
    return NULL;
}

static int test_context_switch(void)
{
    pthread_t th[4];
    g_thread_err = 0;
    for (int i = 0; i < 4; i++) {
        if (pthread_create(&th[i], NULL, thread_vec_worker, (void *)(uintptr_t)(0x31 + i * 0x23)) != 0) {
            fprintf(stderr, "simd_test: pthread_create failed\n");
            return 1;
        }
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    if (g_thread_err) {
        return 1;
    }

    // Verify fork() preserves vector register state and isolates child changes.
    uint8_t parent_pat[16], child_pat[16], check[16];
    vec_fill_pattern(parent_pat, 0xa5);
    vec_fill_pattern(child_pat, 0x5a);
    vec_load_v1(parent_pat);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        vec_store_v1(check);
        if (memcmp(parent_pat, check, 16) != 0) {
            _exit(2);
        }
        vec_load_v1(child_pat);
        sched_yield();
        vec_store_v1(check);
        if (memcmp(child_pat, check, 16) != 0) {
            _exit(3);
        }
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "simd_test: fork child vec check failed status=0x%x\n", status);
        return 1;
    }
    vec_store_v1(check);
    if (memcmp(parent_pat, check, 16) != 0) {
        fprintf(stderr, "simd_test: parent vec corrupted after fork\n");
        return 1;
    }
    printf("  ctx_switch: 4 threads + fork ok\n");
    return 0;
}

static int test_real_sigill(void)
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
#if defined(__riscv)
        __asm__ __volatile__(".word 0x00000000"); // Guaranteed illegal instruction
#elif defined(__aarch64__)
        __asm__ __volatile__(".word 0x00000000"); // UDF #0
#endif
        _exit(99);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGILL) {
        fprintf(stderr, "simd_test: expected SIGILL, got status=0x%x\n", status);
        return 1;
    }
    printf("  sigill: genuine illegal instruction raised SIGILL\n");
    return 0;
}

// ===== SVE (AArch64): lazy state, threads, fork, signal frames, ptrace =====
#if defined(__aarch64__)
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <ucontext.h>

#define HWCAP_SVE_BIT (1UL << 22)
#define SVE_MAX 256 // Bytes of one Z register at the largest vector length

static size_t sve_vl(void)
{
    uint64_t vl;
    __asm__ __volatile__(".arch_extension sve\nrdvl %0, #1" : "=r"(vl));
    return (size_t)vl;
}

// z1 and p1 from memory (VL and VL/8 bytes), and back
static void sve_load(const uint8_t *z, const uint8_t *p)
{
    __asm__ __volatile__(".arch_extension sve\nldr z1, [%0]\nldr p1, [%1]\n" ::"r"(z), "r"(p) : "memory");
}

static void sve_store(uint8_t *z, uint8_t *p)
{
    __asm__ __volatile__(".arch_extension sve\nstr z1, [%0]\nstr p1, [%1]\n" ::"r"(z), "r"(p) : "memory");
}

static void sve_pattern(uint8_t *z, uint8_t *p, size_t vl, uint8_t seed)
{
    for (size_t i = 0; i < vl; i++) {
        z[i] = (uint8_t)(seed + i * 7);
    }
    for (size_t i = 0; i < vl / 8; i++) {
        p[i] = (uint8_t)(seed ^ (i * 29 + 1));
    }
}

static int sve_same(const uint8_t *z, const uint8_t *p, size_t vl)
{
    uint8_t gz[SVE_MAX], gp[SVE_MAX / 8];
    sve_store(gz, gp);
    return memcmp(z, gz, vl) == 0 && memcmp(p, gp, vl / 8) == 0;
}

static volatile int sve_thread_err;

static void *sve_worker(void *arg)
{
    size_t vl = sve_vl();
    uint8_t z[SVE_MAX], p[SVE_MAX / 8];
    sve_pattern(z, p, vl, (uint8_t)(uintptr_t)arg);
    sve_load(z, p);
    for (int i = 0; i < 300; i++) {
        sched_yield();
        if (!sve_same(z, p, vl)) {
            sve_thread_err = 1;
            return NULL;
        }
        z[vl - 1]++; // The upper bits, which NEON does not have
        sve_load(z, p);
    }
    return NULL;
}

static volatile int sve_record_vl;
static volatile int sve_record_match;
static uint8_t sve_sig_z[SVE_MAX];

static void sve_handler(int sig, siginfo_t *info, void *ctx)
{
    (void)sig;
    (void)info;
    ucontext_t *uc = ctx;
    uint8_t *r = (uint8_t *)uc->uc_mcontext.__reserved;
    for (;;) {
        uint32_t magic, size;
        memcpy(&magic, r, 4);
        memcpy(&size, r + 4, 4);
        if (magic == 0 || size == 0) {
            break;
        }
        if (magic == 0x53564501U) { // SVE_MAGIC: vl, flags, then z0..z31
            uint16_t vl;
            memcpy(&vl, r + 8, 2);
            sve_record_vl = vl;
            sve_record_match = memcmp(r + 16 + vl, sve_sig_z, vl) == 0; // z1
        }
        r += size;
    }
    // Clobber z1 and p1: the kernel must give back the interrupted ones
    __asm__ __volatile__(".arch_extension sve\ndup z1.b, #0\npfalse p1.b\n");
}

static int test_sve(void)
{
    if ((getauxval(AT_HWCAP) & HWCAP_SVE_BIT) == 0) {
        printf("  sve: not present (skipped)\n");
        return 0;
    }
    size_t vl = sve_vl();
    if (vl < 16 || vl > SVE_MAX || (vl & 15) != 0) {
        fprintf(stderr, "simd_test: odd SVE vector length %zu\n", vl);
        return 1;
    }
    long pvl = prctl(51 /* PR_SVE_GET_VL */, 0, 0, 0, 0);
    if (pvl < 0 || (size_t)(pvl & 0xffff) != vl) {
        fprintf(stderr, "simd_test: PR_SVE_GET_VL gave %ld, rdvl %zu\n", pvl, vl);
        return 1;
    }

    pthread_t th[4];
    sve_thread_err = 0;
    for (int i = 0; i < 4; i++) {
        if (pthread_create(&th[i], NULL, sve_worker, (void *)(uintptr_t)(0x41 + i * 0x17)) != 0) {
            fprintf(stderr, "simd_test: pthread_create failed\n");
            return 1;
        }
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    if (sve_thread_err) {
        fprintf(stderr, "simd_test: SVE registers corrupted across a context switch\n");
        return 1;
    }

    uint8_t z[SVE_MAX], p[SVE_MAX / 8], cz[SVE_MAX], cp[SVE_MAX / 8];
    sve_pattern(z, p, vl, 0xa7);
    sve_pattern(cz, cp, vl, 0x3c);
    sve_load(z, p);
    pid_t pid = fork();
    if (pid == 0) {
        if (!sve_same(z, p, vl)) {
            _exit(2);
        }
        sve_load(cz, cp);
        sched_yield();
        _exit(sve_same(cz, cp, vl) ? 0 : 3);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (pid < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || !sve_same(z, p, vl)) {
        fprintf(stderr, "simd_test: SVE state across fork wrong (status=0x%x)\n", status);
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sve_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);
    memcpy(sve_sig_z, z, vl);
    sve_load(z, p);
    raise(SIGUSR1);
    int kept = sve_same(z, p, vl);
    signal(SIGUSR1, SIG_DFL);
    if (!kept || sve_record_vl != (int)vl || !sve_record_match) {
        fprintf(stderr, "simd_test: SVE signal frame wrong (kept=%d vl=%d match=%d)\n", kept, sve_record_vl,
                sve_record_match);
        return 1;
    }

    // A tracer reads the stopped child's z1 with NT_ARM_SVE
    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        sve_load(cz, cp);
        raise(SIGSTOP);
        _exit(0);
    }
    waitpid(pid, &status, 0);
    static uint8_t buf[16 + 32 * SVE_MAX + 17 * SVE_MAX / 8 + 16];
    struct iovec iov = {buf, sizeof(buf)};
    long r = ptrace(PTRACE_GETREGSET, pid, (void *)0x405, &iov);
    uint16_t hvl, flags;
    memcpy(&hvl, buf + 8, 2);
    memcpy(&flags, buf + 12, 2);
    int ok = r == 0 && hvl == vl && (flags & 1) && memcmp(buf + 16 + vl, cz, vl) == 0;
    ptrace(PTRACE_CONT, pid, 0, 0);
    waitpid(pid, &status, 0);
    if (!ok) {
        fprintf(stderr, "simd_test: NT_ARM_SVE wrong (r=%ld vl=%u flags=%u)\n", r, hvl, flags);
        return 1;
    }
    printf("  sve: VL=%zu bits, threads + fork + signal frame + ptrace ok\n", vl * 8);
    return 0;
}
#else
static int test_sve(void) { return 0; }
#endif

// ===== 4K-row kernels: scalar vs auto-vectorized SIMD =====

static __attribute__((noinline)) void fill_scalar(uint32_t * __restrict dst, uint32_t val, int n)
{
#pragma clang loop vectorize(disable) interleave(disable)
    for (int i = 0; i < n; i++) {
        dst[i] = val;
    }
}

static __attribute__((noinline)) void fill_simd(uint32_t * __restrict dst, uint32_t val, int n)
{
    for (int i = 0; i < n; i++) {
        dst[i] = val;
    }
}

static __attribute__((noinline)) void blend_scalar(uint32_t * __restrict dst,
                                                   const uint32_t * __restrict src, int n)
{
#pragma clang loop vectorize(disable) interleave(disable)
    for (int i = 0; i < n; i++) {
        uint32_t s = src[i];
        uint32_t d = dst[i];
        uint32_t inv = 255U - (s >> 24);
        uint32_t rb = (((d & 0x00ff00ffU) * inv) >> 8) & 0x00ff00ffU;
        uint32_t ag = ((((d >> 8) & 0x00ff00ffU) * inv) >> 8) & 0x00ff00ffU;
        dst[i] = ((ag << 8) | rb) + s;
    }
}

static __attribute__((noinline)) void blend_simd(uint32_t * __restrict dst,
                                                 const uint32_t * __restrict src, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t s = src[i];
        uint32_t d = dst[i];
        uint32_t inv = 255U - (s >> 24);
        uint32_t rb = (((d & 0x00ff00ffU) * inv) >> 8) & 0x00ff00ffU;
        uint32_t ag = ((((d >> 8) & 0x00ff00ffU) * inv) >> 8) & 0x00ff00ffU;
        dst[i] = ((ag << 8) | rb) + s;
    }
}

static __attribute__((noinline)) void copy_scalar(uint32_t * __restrict dst,
                                                  const uint32_t * __restrict src, int n)
{
#pragma clang loop vectorize(disable) interleave(disable)
    for (int i = 0; i < n; i++) {
        dst[i] = src[i];
    }
}

static __attribute__((noinline)) void copy_simd(uint32_t * __restrict dst,
                                                const uint32_t * __restrict src, int n)
{
    for (int i = 0; i < n; i++) {
        dst[i] = src[i];
    }
}

static double mbps(uint64_t bytes, uint64_t ns)
{
    if (ns == 0) {
        return 0.0;
    }
    return ((double)bytes / (1024.0 * 1024.0)) / ((double)ns / 1e9);
}

static int test_kernels(int bench)
{
    static uint32_t src[ROW_PIXELS] __attribute__((aligned(64)));
    static uint32_t dst_a[ROW_PIXELS] __attribute__((aligned(64)));
    static uint32_t dst_b[ROW_PIXELS] __attribute__((aligned(64)));

    for (int i = 0; i < ROW_PIXELS; i++) {
        src[i] = ((uint32_t)(i & 255) << 24) | 0x00334455U;
        dst_a[i] = 0xff2266aaU;
        dst_b[i] = 0xff2266aaU;
    }

    // Correctness check first
    fill_scalar(dst_a, 0xdeadbeefU, ROW_PIXELS);
    fill_simd(dst_b, 0xdeadbeefU, ROW_PIXELS);
    if (memcmp(dst_a, dst_b, ROW_BYTES) != 0) {
        fprintf(stderr, "simd_test: fill mismatch\n");
        return 1;
    }
    blend_scalar(dst_a, src, ROW_PIXELS);
    blend_simd(dst_b, src, ROW_PIXELS);
    if (memcmp(dst_a, dst_b, ROW_BYTES) != 0) {
        fprintf(stderr, "simd_test: blend mismatch\n");
        return 1;
    }
    copy_scalar(dst_a, src, ROW_PIXELS);
    copy_simd(dst_b, src, ROW_PIXELS);
    if (memcmp(dst_a, dst_b, ROW_BYTES) != 0) {
        fprintf(stderr, "simd_test: copy mismatch\n");
        return 1;
    }

    if (!bench) {
        printf("  kernels: fill/blend/memcpy match\n");
        return 0;
    }

    uint64_t total_bytes = (uint64_t)BENCH_ITERS * ROW_BYTES;
    uint64_t t0, t1, t2;

    t0 = now_ns();
    for (int i = 0; i < BENCH_ITERS; i++) {
        fill_scalar(dst_a, (uint32_t)i, ROW_PIXELS);
    }
    t1 = now_ns();
    for (int i = 0; i < BENCH_ITERS; i++) {
        fill_simd(dst_b, (uint32_t)i, ROW_PIXELS);
    }
    t2 = now_ns();
    printf("  bench fill   4K: scalar %.1f MB/s, simd %.1f MB/s (%.2fx)\n",
           mbps(total_bytes, t1 - t0), mbps(total_bytes, t2 - t1),
           (double)(t1 - t0) / (double)(t2 > t1 ? t2 - t1 : 1));

    t0 = now_ns();
    for (int i = 0; i < BENCH_ITERS; i++) {
        blend_scalar(dst_a, src, ROW_PIXELS);
    }
    t1 = now_ns();
    for (int i = 0; i < BENCH_ITERS; i++) {
        blend_simd(dst_b, src, ROW_PIXELS);
    }
    t2 = now_ns();
    printf("  bench blend  4K: scalar %.1f MB/s, simd %.1f MB/s (%.2fx)\n",
           mbps(total_bytes, t1 - t0), mbps(total_bytes, t2 - t1),
           (double)(t1 - t0) / (double)(t2 > t1 ? t2 - t1 : 1));

    t0 = now_ns();
    for (int i = 0; i < BENCH_ITERS; i++) {
        copy_scalar(dst_a, src, ROW_PIXELS);
    }
    t1 = now_ns();
    for (int i = 0; i < BENCH_ITERS; i++) {
        copy_simd(dst_b, src, ROW_PIXELS);
    }
    t2 = now_ns();
    printf("  bench memcpy 4K: scalar %.1f MB/s, simd %.1f MB/s (%.2fx)\n",
           mbps(total_bytes, t1 - t0), mbps(total_bytes, t2 - t1),
           (double)(t1 - t0) / (double)(t2 > t1 ? t2 - t1 : 1));

    return 0;
}

int main(int argc, char **argv)
{
    int bench = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bench") == 0) {
            bench = 1;
        }
    }
    int fail = 0;
    fail |= test_hwcap();
    fail |= test_affinity();
    fail |= test_context_switch();
    fail |= test_real_sigill();
    fail |= test_sve();
    fail |= test_kernels(bench);
    if (fail) {
        printf("[TEST] simd_test: FAIL\n");
        return 1;
    }
    printf("[TEST] simd_test: PASS\n");
    return 0;
}
