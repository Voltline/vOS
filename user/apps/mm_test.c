// FILE: user/apps/mm_test.c
// Regression tests for demand paging, copy-on-write, mappings, and memory exhaustion.
// Usage: mm_test [case]

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096UL
#define MB   (1024UL * 1024)
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("  %s:%d: %s (errno=%d)\n", __func__, __LINE__, #cond, errno);      \
            return 1;                                                                  \
        }                                                                              \
    } while (0)
#define FAILS(expr, err) CHECK((errno = 0, (long)(expr)) == -1 && errno == (err))

static void *anon(size_t len, int prot, int flags)
{
    return mmap(NULL, len, prot, MAP_ANONYMOUS | flags, -1, 0);
}

static long resident_kb(void)
{
    long size, rss = -1;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f && fscanf(f, "%ld %ld", &size, &rss) != 2) rss = -1;
    if (f) fclose(f);
    return rss * 4;
}

static long meminfo_kb(const char *field)
{
    char line[128], name[32];
    long kb = -1, value;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%31[^:]: %ld", name, &value) == 2 && strcmp(name, field) == 0) {
            kb = value;
            break;
        }
    }
    if (f) fclose(f);
    return kb;
}

static long free_kb(void) { return meminfo_kb("MemAvailable"); }
static size_t ram_mb(void) { return (size_t)meminfo_kb("MemTotal") / 1024; }

// Run fn(arg) in a child and return its wait status.
static int in_child(int (*fn)(void *), void *arg)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) _exit(fn(arg));
    int st = -1;
    return pid > 0 && waitpid(pid, &st, 0) == pid ? st : -1;
}
static int poke(void *p) { *(volatile char *)p = 1; return 0; }
static int peek(void *p) { return *(volatile char *)p & 0; }
#define DIES(fn, p, sig) CHECK(({ int st_ = in_child(fn, p); WIFSIGNALED(st_) && WTERMSIG(st_) == (sig); }))

static int t_lazy(void)
{
    long before = resident_kb();
    char *p = anon(100 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    CHECK(p != MAP_FAILED && resident_kb() - before < 200); // Nothing is allocated up front
    for (int i = 0; i < 10; i++) p[(size_t)i * 10 * MB] = 1;
    long used = resident_kb() - before;
    CHECK(used >= 40 && used < 400);
    CHECK(p[5 * MB] == 0 && p[10 * MB] == 1);
    CHECK(munmap(p, 100 * MB) == 0 && resident_kb() - before < 100);
    DIES(peek, p, SIGSEGV);
    // The heap and a deep stack
    char *h = malloc(3 * MB);
    memset(h, 7, 3 * MB);
    CHECK(h[3 * MB - 1] == 7);
    free(h);
    volatile char deep[4 * MB];
    for (size_t i = 0; i < sizeof(deep); i += PAGE) deep[i] = 1;
    CHECK(deep[2 * MB] == 1);
    return 0;
}

static int t_cow(void)
{
    enum { N = 512 };
    int *p = anon(N * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    for (int i = 0; i < N; i++) p[i * 1024] = i;
    long before = free_kb();
    int to_child[2], to_parent[2];
    char c;
    CHECK(pipe(to_child) == 0 && pipe(to_parent) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < N; i++) if (p[i * 1024] != i) _exit(1);
        (void)!write(to_parent[1], "a", 1);
        (void)!read(to_child[0], &c, 1); // The parent has modified its copy now
        for (int i = 0; i < N; i++) if (p[i * 1024] != i) _exit(2);
        for (int i = 0; i < N; i++) p[i * 1024] = -i;
        _exit(0);
    }
    CHECK(read(to_parent[0], &c, 1) == 1);
    CHECK(before - free_kb() < 1000); // 2 MiB are shared, not copied
    for (int i = 0; i < N; i++) p[i * 1024] = i + 1000;
    (void)!write(to_child[1], "b", 1);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && st == 0);
    for (int i = 0; i < N; i++) CHECK(p[i * 1024] == i + 1000);
    // The kernel writing to user memory must also copy.
    p[0] = 5;
    pid = fork();
    if (pid == 0) {
        int fd = open("/dev/zero", O_RDONLY);
        _exit(read(fd, p, 64) == 64 && p[0] == 0 ? 0 : 1);
    }
    CHECK(waitpid(pid, &st, 0) == pid && st == 0 && p[0] == 5);
    munmap(p, N * PAGE);
    return 0;
}

// Machine code for "return 42", "return 7", and the return itself
#if defined(__aarch64__)
#define INSN_RET_42 0x52800540U // mov w0, #42
#define INSN_RET_7  0x528000e0U // mov w0, #7
#define INSN_RET    0xd65f03c0U // ret
#define SYNC_CODE(p, n) __builtin___clear_cache((char *)(p), (char *)(p) + (n))
#elif defined(__riscv)
#define INSN_RET_42 0x02a00513U // li a0, 42
#define INSN_RET_7  0x00700513U // li a0, 7
#define INSN_RET    0x00008067U // ret
#define SYNC_CODE(p, n) ((void)(p), (void)(n)) // The kernel does it in mprotect()
#endif

static int t_protect(void)
{
    char *p = anon(4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    memset(p, 'x', 4 * PAGE);
    CHECK(mprotect(p + PAGE, PAGE, PROT_READ) == 0 && mprotect(p + 2 * PAGE, PAGE, PROT_NONE) == 0);
    DIES(poke, p + PAGE, SIGSEGV);
    DIES(peek, p + 2 * PAGE, SIGSEGV);
    CHECK(p[PAGE] == 'x');
    p[0] = p[3 * PAGE] = 'y'; // Neighbours are unaffected
    int fd = open("/dev/null", O_WRONLY);
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    FAILS(write(pfd[1], p + 2 * PAGE, 10), EFAULT);
    FAILS(read(open("/dev/zero", O_RDONLY), p + PAGE, 10), EFAULT);
    CHECK(mprotect(p + PAGE, 2 * PAGE, PROT_READ | PROT_WRITE) == 0);
    CHECK(p[2 * PAGE] == 'x' && (p[2 * PAGE] = 'z') == 'z'); // Contents survive PROT_NONE
    CHECK(munmap(p + PAGE, PAGE) == 0);                      // Punch a hole
    DIES(peek, p + PAGE, SIGSEGV);
    CHECK(p[0] == 'y' && p[2 * PAGE] == 'z');
    FAILS(mprotect(p, 4 * PAGE, PROT_READ), ENOMEM); // Covers the hole
    FAILS(mmap(p, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0), EEXIST);
    char *q = mmap(p, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(q == p && q[0] == 0);
    // Pages can be made executable after being written.
    unsigned *code = anon(PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    code[0] = INSN_RET_42;
    code[1] = INSN_RET;
    CHECK(mprotect(code, PAGE, PROT_READ | PROT_EXEC) == 0);
    SYNC_CODE(code, 8);
    CHECK(((int (*)(void))code)() == 42);
    DIES(poke, code, SIGSEGV);
    CHECK(mprotect(code, PAGE, PROT_READ | PROT_WRITE) == 0);
    code[0] = INSN_RET_7;
    CHECK(mprotect(code, PAGE, PROT_READ | PROT_EXEC) == 0);
    SYNC_CODE(code, 8);
    CHECK(((int (*)(void))code)() == 7);
    close(fd);
    return 0;
}

static int file_case(const char *path)
{
    char buf[32] = {0};
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && ftruncate(fd, 2 * PAGE + 100) == 0 && pwrite(fd, "start", 5, 0) == 5);
    char *s = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *v = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(s != MAP_FAILED && v != MAP_FAILED);
    CHECK(memcmp(s, "start", 5) == 0 && memcmp(v, "start", 5) == 0);
    memcpy(v, "local", 5); // Private changes stay private
    CHECK(memcmp(s, "start", 5) == 0 && pread(fd, buf, 5, 0) == 5 && memcmp(buf, "start", 5) == 0);
    memcpy(s + PAGE, "mapped", 6); // Shared changes are visible to read() at once, and vice versa
    CHECK(pread(fd, buf, 6, PAGE) == 6 && memcmp(buf, "mapped", 6) == 0);
    CHECK(pwrite(fd, "written", 7, PAGE) == 7 && memcmp(s + PAGE, "written", 7) == 0);
    CHECK(s[2 * PAGE + 200] == 0);    // The last page is zero-filled
    DIES(peek, s + 3 * PAGE, SIGBUS); // Beyond the end of the file
    pid_t pid = fork();
    if (pid == 0) {
        memcpy(s, "child", 5);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    CHECK(memcmp(s, "child", 5) == 0 && memcmp(v, "local", 5) == 0);
    CHECK(msync(s, 4 * PAGE, MS_SYNC) == 0);
    s[10] = 'k'; // Modified again after msync, written back by munmap
    CHECK(munmap(s, 4 * PAGE) == 0 && munmap(v, 4 * PAGE) == 0 && close(fd) == 0);
    fd = open(path, O_RDONLY);
    CHECK(read(fd, buf, 11) == 11 && memcmp(buf, "child\0\0\0\0\0k", 11) == 0);
    FAILS(mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), EACCES);
    s = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    FAILS(mprotect(s, PAGE, PROT_READ | PROT_WRITE), EACCES);
    close(fd); // The mapping keeps the file alive
    CHECK(unlink(path) == 0 && memcmp(s, "child", 5) == 0 && munmap(s, PAGE) == 0);
    return 0;
}

static int t_file(void)
{
    if (file_case("/tmp/mm-file") || file_case("/home/mm-file")) return 1;
    // A running program cannot be overwritten, but can be replaced.
    FAILS(open("/proc/self/exe", O_WRONLY), ETXTBSY);
    return 0;
}

struct shared {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    sem_t sem;
    int counter;
};

static int t_shared(void)
{
    // Process-shared synchronization in anonymous and named shared memory
    struct shared *sh = anon(sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED);
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(&sh->lock, &ma);
    sem_init(&sh->sem, 1, 0);
    for (int p = 0; p < 4; p++) {
        if (fork() == 0) {
            for (int i = 0; i < 2000; i++) {
                pthread_mutex_lock(&sh->lock);
                sh->counter++;
                pthread_mutex_unlock(&sh->lock);
            }
            sem_post(&sh->sem);
            _exit(0);
        }
    }
    for (int p = 0; p < 4; p++) CHECK(sem_wait(&sh->sem) == 0);
    CHECK(sh->counter == 8000);
    while (wait(NULL) > 0) {}
    munmap(sh, sizeof(*sh));

    int fd = shm_open("/mm-test", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && ftruncate(fd, PAGE) == 0);
    int *a = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int fd2 = shm_open("/mm-test", O_RDWR, 0);
    int *b = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0);
    CHECK(a != b && (*a = 1234) && *b == 1234);
    CHECK(shm_unlink("/mm-test") == 0 && (*b = 9) && *a == 9);
    FAILS(shm_open("/mm-test", O_RDWR, 0), ENOENT);
    return 0;
}

static int t_remap(void)
{
    char *p = anon(4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    for (int i = 0; i < 4; i++) p[(size_t)i * PAGE] = (char)('a' + i);
    char *wall = mmap(p + 4 * PAGE, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(wall == p + 4 * PAGE);
    FAILS(mremap(p, 4 * PAGE, 8 * PAGE, 0), ENOMEM);
    char *q = mremap(p, 4 * PAGE, 300 * PAGE, MREMAP_MAYMOVE);
    CHECK(q != MAP_FAILED && q != p && q[0] == 'a' && q[3 * PAGE] == 'd' && q[299 * PAGE] == 0);
    DIES(peek, p, SIGSEGV);
    CHECK(mremap(q, 300 * PAGE, 2 * PAGE, 0) == q && q[PAGE] == 'b');
    DIES(peek, q + 2 * PAGE, SIGSEGV);
    CHECK(madvise(q, PAGE, MADV_DONTNEED) == 0 && q[0] == 0 && q[PAGE] == 'b');
    // realloc() of large blocks relies on it
    char *h = malloc(MB);
    memset(h, 'h', MB);
    h = realloc(h, 20 * MB);
    CHECK(h && h[0] == 'h' && h[MB - 1] == 'h');
    free(h);
    return 0;
}

static int eat(void *arg)
{
    (void)arg;
    // Each allocation is refused cleanly once memory runs out, after most of RAM.
    size_t total = 0, ram = ram_mb();
    for (;;) {
        char *volatile p = malloc(4 * MB); // volatile: keep the compiler from eliding it
        if (!p) break;
        for (size_t off = 0; off < 4 * MB; off += PAGE) p[off] = 1; // Touch every page
        total += 4;
    }
    if (!(total > ram * 4 / 10 && total < ram && errno == ENOMEM)) { printf("  eat: %zu of %zu MiB, errno %d\n", total, ram, errno); fflush(stdout); }
    return total > ram * 4 / 10 && total < ram && errno == ENOMEM ? 0 : 1;
}

// Passing the caller's frame down keeps the compiler from turning this into a loop.
static int eat_stack(volatile char *caller, int depth)
{
    volatile char frame[64 * 1024];
    for (size_t i = 0; i < sizeof(frame); i += PAGE) frame[i] = caller[0];
    return depth == 0 ? 0 : eat_stack(frame, depth - 1) + frame[0];
}
static int overflow(void *arg)
{
    volatile char zero = 0;
    return eat_stack(&zero, *(int *)arg);
}

static int t_exhaust(void)
{
    long before = free_kb();
    size_t twice = 2 * ram_mb() * MB; // More than RAM, whatever its size
    FAILS(anon(twice, PROT_READ | PROT_WRITE, MAP_PRIVATE), ENOMEM);
    char *reserve = anon(twice, PROT_NONE, MAP_PRIVATE); // Address space alone is free
    CHECK(reserve != MAP_FAILED && mprotect(reserve, MB, PROT_READ | PROT_WRITE) == 0);
    reserve[0] = 1;
    FAILS(mprotect(reserve, twice, PROT_READ | PROT_WRITE), ENOMEM);
    CHECK(munmap(reserve, twice) == 0);
    for (int i = 0; i < 2; i++) {
        int st = in_child(eat, NULL);
        if (st != 0) printf("  eat: status %#x\n", st);
        CHECK(st == 0);
    }
    int shallow = 100, deep = 200; // 6.4 MiB and 12.8 MiB of an 8 MiB stack
    CHECK(in_child(overflow, &shallow) == 0);
    int st = in_child(overflow, &deep);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    // fork() must fail rather than overcommit.
    size_t half = ram_mb() * 6 / 10 * MB; // Fits once, not twice
    char *big = anon(half, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    CHECK(big != MAP_FAILED);
    FAILS(fork(), ENOMEM);
    munmap(big, half);
    CHECK(before - free_kb() < 4000);
    return 0;
}

static volatile int stop;
static void *toucher(void *arg)
{
    char *p = arg;
    unsigned seed = (unsigned)(uintptr_t)&seed;
    while (!stop) {
        size_t i = (size_t)rand_r(&seed) % 256;
        __atomic_fetch_add((int *)(p + i * PAGE), 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static int t_threads(void)
{
    // Threads fault and write while another maps, unmaps, and forks.
    char *p = anon(256 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    pthread_t t[3];
    stop = 0;
    for (int i = 0; i < 3; i++) CHECK(pthread_create(&t[i], NULL, toucher, p) == 0);
    for (int i = 0; i < 150; i++) {
        char *q = anon(32 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
        for (int k = 0; k < 32; k++) q[(size_t)k * PAGE] = (char)i;
        CHECK(q[31 * PAGE] == (char)i && munmap(q, 32 * PAGE) == 0);
        if (i % 10 == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                int sum = 0;
                for (int k = 0; k < 256; k++) sum += *(int *)(p + (size_t)k * PAGE);
                int again = 0;
                for (int k = 0; k < 256; k++) again += *(int *)(p + (size_t)k * PAGE);
                _exit(sum == again ? 0 : 1); // The child's snapshot is stable
            }
            int st;
            CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && st == 0);
        }
    }
    stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    munmap(p, 256 * PAGE);
    return 0;
}

static int t_writev(void)
{
    // Small writev() calls are atomic, so lines from several writers never mix.
    int p[2];
    CHECK(pipe(p) == 0);
    for (int w = 0; w < 4; w++) {
        if (fork() == 0) {
            char text[50];
            memset(text, 'A' + w, sizeof(text));
            struct iovec iov[3] = {{text, 20}, {text, 30}, {"\n", 1}};
            for (int i = 0; i < 200; i++) if (writev(p[1], iov, 3) != 51) _exit(1);
            _exit(0);
        }
    }
    close(p[1]);
    FILE *f = fdopen(p[0], "r");
    char line[256];
    int lines = 0;
    while (fgets(line, sizeof(line), f)) {
        CHECK(strlen(line) == 51);
        for (int i = 1; i < 50; i++) CHECK(line[i] == line[0]);
        lines++;
    }
    CHECK(lines == 800);
    fclose(f);
    while (wait(NULL) > 0) {}
    return 0;
}

static int t_speed(void)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 50; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/true", "true", NULL);
            _exit(1);
        }
        int st;
        CHECK(waitpid(pid, &st, 0) == pid && st == 0);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double ms = ((double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6) / 50;
    printf("  fork+exec+wait: %.2f ms\n", ms);
    return 0;
}

// memfd_create and file seals, as a display server relies on them
static int t_memfd(void)
{
    int fd = memfd_create("buf", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    CHECK(fcntl(fd, F_GET_SEALS) == 0 && ftruncate(fd, 64 * 1024) == 0);
    char link[64] = {0}, path[32];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    CHECK(readlink(path, link, sizeof(link) - 1) > 0 && strncmp(link, "/memfd:buf", 10) == 0);
    char *p = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED);
    strcpy(p + 5000, "sealed");
    char buf[8] = {0};
    CHECK(pread(fd, buf, 6, 5000) == 6 && strcmp(buf, "sealed") == 0);
    FAILS(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE), EBUSY); // The mapping could still write
    CHECK(munmap(p, 64 * 1024) == 0);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) == 0);
    CHECK(fcntl(fd, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE));
    FAILS(ftruncate(fd, 4096), EPERM);
    FAILS(ftruncate(fd, 128 * 1024), EPERM);
    FAILS(pwrite(fd, "x", 1, 0), EPERM);
    FAILS(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), EPERM);
    char *r = mmap(NULL, 64 * 1024, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(r != MAP_FAILED && strcmp(r + 5000, "sealed") == 0);
    FAILS(mprotect(r, 4096, PROT_READ | PROT_WRITE), EACCES);
    char *priv = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0); // A private copy may change
    CHECK(priv != MAP_FAILED && (priv[0] = 1) == 1);
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL) == 0);
    FAILS(fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE), EPERM);
    munmap(r, 64 * 1024);
    munmap(priv, 4096);
    close(fd);

    int plain = memfd_create("plain", 0); // Without MFD_ALLOW_SEALING, sealing itself is sealed
    CHECK(plain >= 0 && fcntl(plain, F_GET_SEALS) == F_SEAL_SEAL);
    FAILS(fcntl(plain, F_ADD_SEALS, F_SEAL_WRITE), EPERM);
    CHECK(write(plain, "abc", 3) == 3);
    close(plain);
    FAILS(fcntl(0, F_GET_SEALS), EINVAL);
    FAILS(memfd_create("x", 0x1000), EINVAL);
    return 0;
}

static long read_vos_mm_kv(const char *key)
{
    FILE *f = fopen("/proc/vos/mm", "r");
    if (!f) return -1;
    char line[128], name[64];
    long val = -1, v;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%63s %ld", name, &v) == 2 && strcmp(name, key) == 0) {
            val = v;
            break;
        }
    }
    fclose(f);
    return val;
}

static void *r1_churn_worker(void *arg)
{
    (void)arg;
    size_t sz = 64 * PAGE;
    for (int i = 0; i < 50; i++) {
        char *p = anon(sz, PROT_READ | PROT_WRITE, MAP_PRIVATE);
        if (p == MAP_FAILED) return (void *)1;
        for (size_t off = 0; off < sz; off += PAGE) {
            p[off] = (char)(i + (int)(off / PAGE));
        }
        munmap(p, sz);
    }
    return NULL;
}

static int t_r1_perf(void)
{
    struct rusage r0, r1;

    // 1. Sequential anonymous fault-around (4 KiB batching, hugepages disabled).
    size_t len2 = 2 * MB;
    char *p = anon(len2, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    CHECK(p != MAP_FAILED);
    CHECK(madvise(p, len2, MADV_NOHUGEPAGE) == 0);
    long bp0 = read_vos_mm_kv("anon_batch_pages");
    long bf0 = read_vos_mm_kv("anon_batch_faults");
    CHECK(bp0 >= 0 && bf0 >= 0);
    CHECK(getrusage(RUSAGE_SELF, &r0) == 0);
    for (size_t off = 0; off < len2; off += PAGE) {
        p[off] = (char)((off / PAGE) & 0xff);
    }
    CHECK(getrusage(RUSAGE_SELF, &r1) == 0);
    long bp1 = read_vos_mm_kv("anon_batch_pages");
    long bf1 = read_vos_mm_kv("anon_batch_faults");
    long seq_flt = r1.ru_minflt - r0.ru_minflt;
    for (size_t off = 0; off < len2; off += PAGE) {
        CHECK((unsigned char)p[off] == ((off / PAGE) & 0xff));
    }
    printf("  r1 seq-2M: minflt=%ld batch_faults=%ld batch_pages=%ld\n",
           seq_flt, bf1 - bf0, bp1 - bp0);
    CHECK(seq_flt < 80);
    CHECK(bp1 - bp0 >= 400);
    CHECK(munmap(p, len2) == 0);

    // 2. Reverse sequential (stack-like downward growth).
    size_t lenr = 256 * 1024;
    volatile char *r = (volatile char *)anon(lenr, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    CHECK(r != MAP_FAILED);
    CHECK(madvise((void *)r, lenr, MADV_NOHUGEPAGE) == 0);
    long rbp0 = read_vos_mm_kv("anon_batch_pages");
    long rbf0 = read_vos_mm_kv("anon_batch_faults");
    CHECK(getrusage(RUSAGE_SELF, &r0) == 0);
    for (size_t i = lenr / PAGE; i > 0; i--) {
        r[(i - 1) * PAGE] = (char)(i & 0xff);
    }
    CHECK(getrusage(RUSAGE_SELF, &r1) == 0);
    long rbp1 = read_vos_mm_kv("anon_batch_pages");
    long rbf1 = read_vos_mm_kv("anon_batch_faults");
    long rev_flt = r1.ru_minflt - r0.ru_minflt;
    for (size_t i = 0; i < lenr / PAGE; i++) {
        CHECK((unsigned char)r[i * PAGE] == ((i + 1) & 0xff));
    }
    printf("  r1 rev-256K: addr=0x%lx minflt=%ld batch_faults=%ld batch_pages=%ld\n",
           (unsigned long)(uintptr_t)r, rev_flt, rbf1 - rbf0, rbp1 - rbp0);
    CHECK(rev_flt < 20);
    CHECK(munmap((void *)r, lenr) == 0);

    // 3. MAP_POPULATE eagerly backs pages with zero faults on touch.
    size_t lenp = 512 * 1024;
    char *mp = mmap(NULL, lenp, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    CHECK(mp != MAP_FAILED);
    CHECK(getrusage(RUSAGE_SELF, &r0) == 0);
    for (size_t off = 0; off < lenp; off += PAGE) {
        mp[off] = (char)(0x55 ^ ((off / PAGE) & 0xff));
    }
    CHECK(getrusage(RUSAGE_SELF, &r1) == 0);
    long pop_flt = r1.ru_minflt - r0.ru_minflt;
    printf("  r1 populate-512K: minflt=%ld\n", pop_flt);
    CHECK(pop_flt <= 1);
    CHECK(munmap(mp, lenp) == 0);

    // 4. PMM per-hart free-page cache hits under multi-threaded churn.
    long ah0 = read_vos_mm_kv("pcp_alloc_hits");
    long fh0 = read_vos_mm_kv("pcp_free_hits");
    CHECK(ah0 >= 0 && fh0 >= 0);
    pthread_t th[2];
    for (int i = 0; i < 2; i++) CHECK(pthread_create(&th[i], NULL, r1_churn_worker, NULL) == 0);
    for (int i = 0; i < 2; i++) {
        void *res = NULL;
        CHECK(pthread_join(th[i], &res) == 0 && res == NULL);
    }
    long ah1 = read_vos_mm_kv("pcp_alloc_hits");
    long fh1 = read_vos_mm_kv("pcp_free_hits");
    printf("  r1 pcp churn: alloc_hits=+%ld free_hits=+%ld\n", ah1 - ah0, fh1 - fh0);
    CHECK(ah1 - ah0 >= 2000);
    CHECK(fh1 - fh0 >= 2000);
    return 0;
}

static const struct { const char *name; int (*fn)(void); } tests[] = {
    {"lazy", t_lazy}, {"cow", t_cow}, {"protect", t_protect}, {"file", t_file}, {"shared", t_shared},
    {"remap", t_remap}, {"exhaust", t_exhaust}, {"threads", t_threads}, {"writev", t_writev},
    {"memfd", t_memfd}, {"r1", t_r1_perf}, {"speed", t_speed},
};

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int failed = 0, ran = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        int bad = tests[i].fn();
        printf("  %-8s %s\n", tests[i].name, bad ? "FAIL" : "ok");
        failed += bad;
        ran++;
    }
    printf("[TEST] mm_test: %s (%d/%d)\n", failed ? "FAIL" : "PASS", ran - failed, ran);
    return failed != 0;
}
