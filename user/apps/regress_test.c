// FILE: user/apps/regress_test.c
// Regression checks for bugs found by the 2026-12-26 syscall fuzzing and stress tests, and the
// 2026-12-28 network stress tests and the 2026-12-30 Unix socket, terminal and file lock tests, and
// the performance and low-memory work after them, and the 2026-12-31 shell and utility tests: each
// case is the report's reproducer, shrunk.
// Run as root (for the real-time cases).

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#define FUTEX_LOCK_PI 6
#define FUTEX_TRYLOCK_PI 8
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <signal.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            printf("FAIL line %d: %s (errno=%d)\n", __LINE__, #cond, errno);     \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// Fuzz #1: F_SETFL must not clear O_PATH (which skipped the permission check at open).
static void test_opath_setfl(void)
{
    int fd = open("/etc/passwd", O_PATH | O_RDONLY);
    CHECK(fd >= 0);
    char buf[8];
    CHECK(read(fd, buf, sizeof(buf)) == -1 && errno == EBADF);
    CHECK(fcntl(fd, F_SETFL, 0) == -1 && errno == EBADF);
    CHECK((fcntl(fd, F_GETFL) & O_PATH) != 0);
    CHECK(read(fd, buf, sizeof(buf)) == -1 && errno == EBADF);
    close(fd);
    int rw = open("/tmp/regress.flags", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fcntl(rw, F_SETFL, O_NONBLOCK | O_APPEND) == 0);
    int fl = fcntl(rw, F_GETFL);
    CHECK((fl & O_ACCMODE) == O_RDWR && (fl & O_NONBLOCK) && (fl & O_APPEND));
    close(rw);
    // A FIFO opened with O_PATH has no pipe ends to close.
    unlink("/tmp/regress.fifo");
    CHECK(mkfifo("/tmp/regress.fifo", 0600) == 0);
    int ff = open("/tmp/regress.fifo", O_PATH);
    CHECK(ff >= 0);
    fcntl(ff, F_SETFL, 0);
    CHECK(close(ff) == 0);
    unlink("/tmp/regress.fifo");
}

// Fuzz #2: path lookup through /proc/self/cwd and /proc/self/fd/N under ns_lock.
static void test_procfs_links(void)
{
    char cwd[256];
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
    CHECK(chdir("/tmp") == 0);
    rmdir("/tmp/regress.dir");
    CHECK(mkdir("/proc/self/cwd/regress.dir", 0700) == 0);
    int d = open("/tmp/regress.dir", O_RDONLY | O_DIRECTORY);
    CHECK(d >= 0);
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d/a", d);
    int f = open(path, O_WRONLY | O_CREAT, 0600);
    CHECK(f >= 0);
    close(f);
    CHECK(open("/proc/self/cwd/regress.dir/a", O_RDONLY) >= 0);
    CHECK(unlink("/proc/self/cwd/regress.dir/a") == 0);
    CHECK(rmdir("/tmp/regress.dir") == 0);
    close(d);
    // Readers through the link while another process creates and removes directories
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 300; i++) {
            mkdir("/tmp/regress.w", 0700);
            rmdir("/tmp/regress.w");
        }
        _exit(0);
    }
    for (int i = 0; i < 300; i++) {
        int r = open("/proc/self/cwd/regress.flags", O_RDONLY);
        if (r >= 0) {
            close(r);
        }
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st));
    CHECK(chdir(cwd) == 0);
}

// Fuzz #4: /dev/fd/N nodes themselves (not followed).
static void test_devfd_node(void)
{
    CHECK(utimensat(AT_FDCWD, "/dev/fd/0", NULL, AT_SYMLINK_NOFOLLOW) == 0 || errno != 0);
    struct stat st;
    CHECK(fstatat(AT_FDCWD, "/dev/fd/0", &st, AT_SYMLINK_NOFOLLOW) == 0);
}

static long futex(uint32_t *uaddr, int op, uint32_t val)
{
    return syscall(SYS_futex, uaddr, op, val, NULL, NULL, 0);
}

// Fuzz #3: a PI futex word on a read-only page is EFAULT, not an endless loop.
static void test_pi_readonly(void)
{
    uint32_t *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(ro != MAP_FAILED);
    CHECK(futex(ro, FUTEX_TRYLOCK_PI, 0) == -1 && errno == EFAULT);
    CHECK(futex(ro, FUTEX_LOCK_PI, 0) == -1 && errno == EFAULT);
    munmap(ro, 4096);
}

// Stress K1: two threads contending for a PI mutex must keep going.
static pthread_mutex_t pi_lock;
static volatile long pi_count;
static volatile int pi_stop;

static void *pi_worker(void *arg)
{
    (void)arg;
    while (!pi_stop) {
        pthread_mutex_lock(&pi_lock);
        pi_count++;
        pthread_mutex_unlock(&pi_lock);
    }
    return NULL;
}

static void test_pi_contention(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&pi_lock, &a);
    pthread_t t[4];
    for (int i = 0; i < 4; i++) {
        pthread_create(&t[i], NULL, pi_worker, NULL);
    }
    long last = -1;
    int stuck = 0;
    for (int i = 0; i < 20; i++) {
        usleep(100000);
        long c = pi_count;
        stuck = c == last ? stuck + 1 : 0;
        last = c;
    }
    CHECK(stuck < 5); // Never half a second without progress
    pi_stop = 1;
    if (stuck < 5) {
        for (int i = 0; i < 4; i++) {
            pthread_join(t[i], NULL);
        }
    }
    printf("regress: PI mutex, 4 threads, %ld acquisitions in 2 s\n", last);
}

// Stress K2: priority inversion on one hart. Low (FIFO 10) holds the lock for 300 ms of work,
// medium (FIFO 20) spins for 2 s, high (FIFO 30) wants the lock. With inheritance, high waits
// for about the 300 ms of work, not for medium.
static pthread_mutex_t inv_lock;
static volatile int inv_phase;
static double inv_waited;

static void spin_for(double s)
{
    double end = now() + s;
    while (now() < end) {
    }
}

static void set_fifo(int prio)
{
    struct sched_param sp = {.sched_priority = prio};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

static void *inv_low(void *arg)
{
    (void)arg;
    set_fifo(10);
    pthread_mutex_lock(&inv_lock);
    inv_phase = 1;
    spin_for(0.3);
    pthread_mutex_unlock(&inv_lock);
    return NULL;
}

static void *inv_medium(void *arg)
{
    (void)arg;
    set_fifo(20);
    spin_for(2.0);
    return NULL;
}

static void *inv_high(void *arg)
{
    (void)arg;
    set_fifo(30);
    double t0 = now();
    pthread_mutex_lock(&inv_lock);
    inv_waited = now() - t0;
    pthread_mutex_unlock(&inv_lock);
    return NULL;
}

static void test_inversion(void)
{
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(0, &one);
    CHECK(sched_setaffinity(0, sizeof(one), &one) == 0); // Threads inherit it
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&inv_lock, &a);
    set_fifo(40); // Above all three while starting them
    pthread_t lo, me, hi;
    pthread_create(&lo, NULL, inv_low, NULL);
    while (!inv_phase) {
        usleep(1000);
    }
    pthread_create(&me, NULL, inv_medium, NULL);
    pthread_create(&hi, NULL, inv_high, NULL);
    struct sched_param sp = {0};
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp); // Out of their way
    pthread_join(hi, NULL);
    pthread_join(lo, NULL);
    pthread_join(me, NULL);
    printf("regress: priority inversion: high waited %.0f ms\n", inv_waited * 1e3);
    CHECK(inv_waited < 1.0);
    cpu_set_t all;
    CPU_ZERO(&all);
    for (int i = 0; i < 64; i++) {
        CPU_SET(i, &all);
    }
    sched_setaffinity(0, sizeof(all), &all);
}

// Stress K5 and fuzz #6: a busy SCHED_FIFO thread leaves an ordinary process on its hart
// about 5% (Linux's real-time throttling), instead of nothing.
static void test_rt_throttle(void)
{
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(0, &one);
    volatile long *count = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(count != MAP_FAILED);
    pid_t normal = fork();
    if (normal == 0) {
        sched_setaffinity(0, sizeof(one), &one);
        for (;;) {
            (*count)++;
        }
    }
    usleep(100000);
    pid_t rt = fork();
    if (rt == 0) {
        sched_setaffinity(0, sizeof(one), &one);
        struct sched_param sp = {.sched_priority = 10};
        // musl's sched_setscheduler() is a stub (ENOSYS): the system call itself
        CHECK(syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp) == 0);
        spin_for(2.5);
        _exit(0);
    }
    usleep(300000);
    long before = *count;
    waitpid(rt, NULL, 0);
    long during = *count - before; // About 2.2 s with the FIFO thread spinning
    usleep(200000);
    long base = *count;
    usleep(500000);
    long alone = *count - base; // 0.5 s alone
    kill(normal, SIGKILL);
    waitpid(normal, NULL, 0);
    double share = alone > 0 ? (double)during / 2.2 / ((double)alone / 0.5) : 0;
    printf("regress: rt throttle: an ordinary process got %.1f%% of a hart beside SCHED_FIFO\n", share * 100);
    CHECK(share > 0.01 && share < 0.3);
}

// Fuzz U1: a multithreaded process killed while its threads exit, exec, or sleep must always be
// reaped. Variants: the leader leaves alone with SYS_exit (another thread exits last), the leader
// execs, the threads sleep or spin.
static void *u1_thread(void *arg)
{
    long mode = (long)arg;
    if (mode == 1) {
        usleep(1000);
        syscall(SYS_exit, 0);
    }
    for (;;) {
        if (mode == 2) {
            usleep(100);
        }
    }
    return NULL;
}

static void test_reap_killed_threads(void)
{
    int stuck = 0;
    for (int i = 0; i < 300 && !stuck; i++) {
        int variant = i % 4;
        pid_t pid = fork();
        if (pid == 0) {
            pthread_t t;
            pthread_create(&t, NULL, u1_thread, (void *)(long)(variant == 0 ? 1 : 2));
            pthread_create(&t, NULL, u1_thread, (void *)3L);
            if (variant == 0) {
                syscall(SYS_exit, 0); // The leader alone
            } else if (variant == 1) {
                char *argv[] = {"/bin/true", NULL};
                execv(argv[0], argv);
            } else if (variant == 2) {
                usleep(2000);
                syscall(SYS_exit_group, 3);
            }
            for (;;) {
                usleep(100);
            }
        }
        usleep((unsigned)(i * 37 % 3000));
        kill(pid, SIGKILL);
        double end = now() + 3.0;
        int st = 0;
        pid_t r = 0;
        while ((r = waitpid(pid, &st, WNOHANG)) == 0 && now() < end) {
            usleep(1000);
        }
        if (r != pid) {
            printf("regress: reap: child %d (variant %d) not reaped after 3 s\n", pid, variant);
            stuck = 1;
        }
    }
    CHECK(!stuck);
    if (!stuck) {
        printf("regress: reap: 300 killed multithreaded children all reaped\n");
    }
}

static long meminfo_kb(const char *key)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    long v = -1;
    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, strlen(key)) == 0) {
            v = atol(line + strlen(key));
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

// Stress K3: with a reader on a cached file, anonymous memory beyond MemFree must come from
// reclaiming that file's cache, not from the OOM killer.
static void test_reclaim_under_reader(void)
{
    const char *path = "/root/regress.cache";
    struct statvfs vfs;
    long total = meminfo_kb("MemTotal:") * 1024L;
    CHECK(statvfs("/root", &vfs) == 0 && total > 0);
    long room = (long)(vfs.f_bavail * vfs.f_frsize) - (64L << 20);
    long size = total * 6 / 10 < room ? total * 6 / 10 : room;
    size &= ~((1L << 20) - 1);
    if (size < (32L << 20)) {
        printf("regress: reclaim: skipped, %ld MiB free on /root\n", room >> 20);
        return;
    }
    static char chunk[1 << 16];
    memset(chunk, 0x5a, sizeof(chunk));
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    for (long off = 0; off < size; off += sizeof(chunk)) {
        CHECK(write(fd, chunk, sizeof(chunk)) == (ssize_t)sizeof(chunk));
    }
    fsync(fd);
    for (long off = 0; off < size; off += sizeof(chunk)) { // Into the page cache
        CHECK(pread(fd, chunk, sizeof(chunk), off) == (ssize_t)sizeof(chunk));
    }
    long free_kb = meminfo_kb("MemFree:");
    long want = free_kb * 1024L + size * 6 / 10; // Most of the cached file must be reclaimed
    if (want > total * 85 / 100) {
        want = total * 85 / 100; // Under the commit limit
    }
    if (want < free_kb * 1024L + (16L << 20)) {
        printf("regress: reclaim: skipped, too little cache to need reclaiming\n");
        close(fd);
        unlink(path);
        return;
    }
    printf("regress: reclaim: %ld MiB cached, taking %ld MiB\n", size >> 20, want >> 20); // Slow kernels stay talkative
    pid_t reader = fork();
    if (reader == 0) {
        for (;;) {
            for (long off = 0; off < size; off += sizeof(chunk)) {
                if (pread(fd, chunk, sizeof(chunk), off) != (ssize_t)sizeof(chunk)) {
                    _exit(1);
                }
            }
        }
    }
    usleep(200000);
    pid_t eater = fork();
    if (eater == 0) {
        char *m = mmap(NULL, (size_t)want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            _exit(2);
        }
        for (long off = 0; off < want; off += 4096) {
            m[off] = 1;
        }
        _exit(0);
    }
    int st = 0;
    CHECK(waitpid(eater, &st, 0) == eater);
    bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    CHECK(ok);
    kill(reader, SIGKILL);
    waitpid(reader, NULL, 0);
    printf("regress: reclaim: %ld MiB anonymous with a reader on a %ld MiB cached file: %s\n",
           want >> 20, size >> 20, ok ? "ok" : WIFSIGNALED(st) ? "killed" : "failed");
    close(fd);
    unlink(path);
}

// Map `size` bytes of `path` read-only and read every page; returns the mapping.
static const unsigned char *map_and_touch(const char *path, long size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    const unsigned char *m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        return NULL;
    }
    volatile unsigned sum = 0;
    for (long off = 0; off < size; off += 4096) {
        sum += m[off];
    }
    return m;
}

static bool mapping_intact(const unsigned char *m, long size)
{
    for (long off = 0; off < size; off += 4096) {
        if (m[off] != 0x5a || m[off + 4095] != 0x5a) {
            return false;
        }
    }
    return true;
}

static bool eat_anonymous(long want)
{
    char *m = mmap(NULL, (size_t)want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        return false;
    }
    for (long off = 0; off < want; off += 4096) {
        m[off] = 1;
    }
    munmap(m, (size_t)want);
    return true;
}

static long reclaimed_mapped(void)
{
    FILE *f = fopen("/proc/vos/mm", "r");
    char line[128];
    long v = -1;
    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, "reclaim_unmapped ", 17) == 0) {
            v = atol(line + 17);
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

// C-e: page-cache pages that are mapped must be reclaimable too, both when another process maps
// them and when the process that needs the memory maps them itself; the mappings then read the
// file again.
static void test_reclaim_mapped(void)
{
    const char *path = "/root/regress.mapped";
    struct statvfs vfs;
    long total = meminfo_kb("MemTotal:") * 1024L;
    CHECK(statvfs("/root", &vfs) == 0 && total > 0);
    long room = (long)(vfs.f_bavail * vfs.f_frsize) - (64L << 20);
    long size = total * 6 / 10 < room ? total * 6 / 10 : room;
    size &= ~((1L << 20) - 1);
    if (size < (32L << 20)) {
        printf("regress: reclaim_mapped: skipped, %ld MiB free on /root\n", room >> 20);
        return;
    }
    static char chunk[1 << 16];
    memset(chunk, 0x5a, sizeof(chunk));
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    for (long off = 0; off < size; off += sizeof(chunk)) {
        CHECK(write(fd, chunk, sizeof(chunk)) == (ssize_t)sizeof(chunk));
    }
    fsync(fd);
    close(fd);
    long before = reclaimed_mapped();
    CHECK(before >= 0);
    printf("regress: reclaim_mapped: %ld MiB file written, mapping it in another process\n", size >> 20);

    // Another process holds the mapping while this one needs the memory.
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t holder = fork();
    if (holder == 0) {
        const unsigned char *m = map_and_touch(path, size);
        char c = m ? 'y' : 'n';
        write(ready[1], &c, 1);
        pause();
        _exit(0);
    }
    char c = 0;
    CHECK(read(ready[0], &c, 1) == 1 && c == 'y');
    long want = meminfo_kb("MemFree:") * 1024L + size / 2;
    if (want > total * 85 / 100) {
        want = total * 85 / 100;
    }
    pid_t eater = fork();
    if (eater == 0) {
        _exit(eat_anonymous(want) ? 0 : 2);
    }
    int st = 0;
    CHECK(waitpid(eater, &st, 0) == eater);
    bool ok1 = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    CHECK(ok1);
    kill(holder, SIGKILL);
    waitpid(holder, NULL, 0);
    close(ready[0]);
    close(ready[1]);

    // The process maps the file itself, then needs the memory, then reads the file again.
    printf("regress: reclaim_mapped: other process %s, now the mapping process itself\n", ok1 ? "ok" : "failed");
    pid_t self = fork();
    if (self == 0) {
        const unsigned char *m = map_and_touch(path, size);
        if (!m) {
            _exit(3);
        }
        long more = meminfo_kb("MemFree:") * 1024L + size / 2;
        if (more > total * 85 / 100 - size / 4) {
            more = total * 85 / 100 - size / 4;
        }
        if (!eat_anonymous(more)) {
            _exit(2);
        }
        _exit(mapping_intact(m, size) ? 0 : 4);
    }
    st = 0;
    CHECK(waitpid(self, &st, 0) == self);
    bool ok2 = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    CHECK(ok2);
    long unmapped = reclaimed_mapped() - before;
    CHECK(unmapped > 0);
    printf("regress: reclaim_mapped: %ld MiB mapped file, %ld pages unmapped: %s, %s\n", size >> 20, unmapped,
           ok1 ? "ok" : "failed", ok2 ? "ok" : WIFSIGNALED(st) ? "killed" : "failed");
    unlink(path);
}

// A loopback listener on an ephemeral port, with `backlog`
static int loopback_listener(int backlog, struct sockaddr_in *addr)
{
    int l = socket(AF_INET, SOCK_STREAM, 0);
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(*addr);
    CHECK(l >= 0 && bind(l, (struct sockaddr *)addr, sizeof(*addr)) == 0 && listen(l, backlog) == 0 &&
          getsockname(l, (struct sockaddr *)addr, &len) == 0);
    return l;
}

static int socket_error(int fd)
{
    int err = -1;
    socklen_t len = sizeof(err);
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0);
    return err;
}

// A non-blocking connect() to a loopback listener whose backlog is full was EAGAIN, and then
// never learned the outcome: it is EINPROGRESS, and done once accept() makes room, or refused
// when the listener goes away.
static void test_connect_backlog(void)
{
    struct sockaddr_in addr;
    int l = loopback_listener(1, &addr);
    int first = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(first, (struct sockaddr *)&addr, sizeof(addr)) == 0); // Fills the backlog
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    errno = 0;
    CHECK(connect(c, (struct sockaddr *)&addr, sizeof(addr)) == -1 && errno == EINPROGRESS);
    CHECK(connect(c, (struct sockaddr *)&addr, sizeof(addr)) == -1 && errno == EALREADY);
    struct pollfd p = {c, POLLOUT, 0};
    CHECK(poll(&p, 1, 100) == 0); // Still waiting
    int a1 = accept(l, NULL, NULL);
    CHECK(a1 >= 0);
    p.revents = 0;
    CHECK(poll(&p, 1, 2000) == 1 && (p.revents & POLLOUT) && !(p.revents & POLLERR));
    CHECK(socket_error(c) == 0);
    int a2 = accept(l, NULL, NULL);
    CHECK(a2 >= 0);
    CHECK(write(c, "x", 1) == 1);
    char ch = 0;
    CHECK(read(a2, &ch, 1) == 1 && ch == 'x');

    // The backlog is full again, and the listener closes: refused
    int d = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int e = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(connect(d, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    errno = 0;
    CHECK(connect(e, (struct sockaddr *)&addr, sizeof(addr)) == -1 && errno == EINPROGRESS);
    close(l);
    p = (struct pollfd){e, POLLOUT, 0};
    CHECK(poll(&p, 1, 2000) == 1 && (p.revents & POLLOUT));
    CHECK(socket_error(e) == ECONNREFUSED);
    int fds[] = {first, c, a1, a2, d, e};
    for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
        close(fds[i]);
    }
}

// UDP datagrams above 1472 bytes were refused with EMSGSIZE: up to 65507 go, in fragments
// beyond the loopback.
static void test_udp_large(void)
{
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    CHECK(bind(a, (struct sockaddr *)&addr, sizeof(addr)) == 0 && getsockname(a, (struct sockaddr *)&addr, &len) == 0);
    struct timeval tv = {2, 0};
    setsockopt(a, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(a, SOL_SOCKET, SO_RCVBUF, &(int){1 << 18}, sizeof(int));
    static unsigned char out[65508], in[65536];
    for (size_t i = 0; i < sizeof(out); i++) {
        out[i] = (unsigned char)(i * 7);
    }
    static const size_t sizes[] = {1472, 1473, 9000, 65507};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        CHECK(sendto(b, out, sizes[i], 0, (struct sockaddr *)&addr, sizeof(addr)) == (ssize_t)sizes[i]);
        CHECK(recv(a, in, sizeof(in), 0) == (ssize_t)sizes[i] && memcmp(in, out, sizes[i]) == 0);
    }
    errno = 0;
    CHECK(sendto(b, out, 65508, 0, (struct sockaddr *)&addr, sizeof(addr)) == -1 && errno == EMSGSIZE);
    close(a);
    close(b);
}

// Opening /dev/pts/N while its master closed could free the terminal twice: the path walk found
// the slave before the close and took its reference after it.
static volatile int pty_race_stop;
static char pty_race_name[64] = "/dev/pts/0";
static void *pty_race_opener(void *arg)
{
    (void)arg;
    char name[64];
    while (!pty_race_stop) {
        memcpy(name, pty_race_name, sizeof(name));
        int s = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (s >= 0) {
            close(s);
        }
    }
    return NULL;
}

static void test_pty_open_close(void)
{
    pthread_t th[3];
    for (int i = 0; i < 3; i++) {
        pthread_create(&th[i], NULL, pty_race_opener, NULL);
    }
    double end = now() + 10;
    long pairs = 0;
    while (now() < end) {
        int m = posix_openpt(O_RDWR | O_NOCTTY);
        if (m < 0) {
            continue;
        }
        grantpt(m);
        unlockpt(m);
        ptsname_r(m, pty_race_name, sizeof(pty_race_name));
        close(m);
        pairs++;
    }
    pty_race_stop = 1;
    for (int i = 0; i < 3; i++) {
        pthread_join(th[i], NULL);
    }
    CHECK(pairs > 0);
}

// One user could take every pseudo-terminal; the last ones are kept for root.
static void test_pty_reserve(void)
{
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t c = fork();
    if (c == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            _exit(2);
        }
        struct rlimit rl = {4096, 4096};
        setrlimit(RLIMIT_NOFILE, &rl);
        int n = 0;
        while (posix_openpt(O_RDWR | O_NOCTTY) >= 0) {
            n++;
        }
        if (write(p[1], &n, sizeof(n)) != sizeof(n)) {
            _exit(3);
        }
        pause();
        _exit(0);
    }
    int n = -1;
    CHECK(read(p[0], &n, sizeof(n)) == sizeof(n));
    printf("  uid 1000 opened %d terminals\n", n);
    CHECK(n > 0 && n <= 256 - 32);
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(m >= 0); // Root still gets one
    if (m >= 0) {
        close(m);
    }
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    close(p[0]);
    close(p[1]);
}

// A POSIX lock taken through an O_CLOEXEC descriptor stayed after exec(), and after the exit,
// held by a process that was gone.
static int lock_probe(const char *path)
{
    int fd = open(path, O_RDWR);
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int r = fcntl(fd, F_GETLK, &fl);
    close(fd);
    return r == 0 ? fl.l_type : -1;
}

static void test_lock_exec(void)
{
    const char *path = "/tmp/regress.lockexec";
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t c = fork();
    if (c == 0) {
        int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        if (fd < 0 || fcntl(fd, F_SETLK, &fl) != 0) {
            _exit(2);
        }
        close(p[0]);
        dup2(p[1], 0); // The exec'd sleep keeps the pipe, so the parent knows it is running
        execl("/bin/sleep", "sleep", "2", (char *)NULL);
        _exit(3);
    }
    close(p[1]);
    usleep(700000); // sleep is running, with no descriptor for the file
    CHECK(lock_probe(path) == F_UNLCK);
    waitpid(c, NULL, 0);
    CHECK(lock_probe(path) == F_UNLCK);
    close(p[0]);
}

// Two processes taking two locks crosswise both waited forever; one gets EDEADLK.
static void test_lock_deadlock(void)
{
    int fd = open("/tmp/regress.deadlk", O_RDWR | O_CREAT, 0666);
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t c = fork();
    if (c == 0) {
        struct flock a = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 100, .l_len = 1};
        fcntl(fd, F_SETLKW, &a);
        if (write(p[1], "x", 1) < 0) {
            _exit(4);
        }
        usleep(300000);
        alarm(5);
        struct flock b = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1};
        int r = fcntl(fd, F_SETLKW, &b);
        _exit(r == 0 ? 0 : errno == EDEADLK ? 1 : 2);
    }
    struct flock b = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1};
    CHECK(fcntl(fd, F_SETLKW, &b) == 0);
    char x;
    CHECK(read(p[0], &x, 1) == 1);
    alarm(5);
    struct flock a = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 100, .l_len = 1};
    int r = fcntl(fd, F_SETLKW, &a);
    int e = errno;
    if (r != 0) {
        struct flock u = {.l_type = F_UNLCK, .l_whence = SEEK_SET};
        fcntl(fd, F_SETLK, &u); // Let the child have its lock
    }
    int st;
    waitpid(c, &st, 0);
    alarm(0);
    int child = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    CHECK((r != 0 && e == EDEADLK && child == 0) || (r == 0 && child == 1));
    close(fd);
    close(p[0]);
    close(p[1]);
}

// A user could queue datagrams until the kernel ran out of memory; it now gets ENOBUFS at a
// share of it, and descriptors in flight stop at RLIMIT_NOFILE.
static int unix_inflight_check(void)
{
    // Descriptors in flight stop at the soft RLIMIT_NOFILE
    struct rlimit rl;
    getrlimit(RLIMIT_NOFILE, &rl);
    struct rlimit low = {64, rl.rlim_max};
    setrlimit(RLIMIT_NOFILE, &low);
    int sp[2], pp[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) != 0 || pipe(pp) != 0) {
        return 13;
    }
    int fds[16];
    for (int i = 0; i < 16; i++) {
        fds[i] = pp[0];
    }
    int sent = 0, e = 0;
    for (int k = 0; k < 10; k++) {
        char cbuf[CMSG_SPACE(sizeof(fds))];
        struct iovec iov = {"x", 1};
        struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(fds));
        memcpy(CMSG_DATA(cm), fds, sizeof(fds));
        if (sendmsg(sp[0], &mh, MSG_DONTWAIT) < 0) {
            e = errno;
            break;
        }
        sent += 16;
    }
    printf("  %d descriptors in flight with RLIMIT_NOFILE 64, then errno %d\n", sent, e);
    close(sp[0]);
    close(sp[1]);
    close(pp[0]);
    close(pp[1]);
    setrlimit(RLIMIT_NOFILE, &rl);
    return sent <= 64 && e == ETOOMANYREFS ? 0 : 15;
}

static void test_unix_limits(void)
{
    pid_t c = fork();
    if (c == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            _exit(10);
        }
        int r = unix_inflight_check();
        if (r != 0) {
            _exit(r);
        }
        static char buf[4096];
        int big = 1 << 20, err = 0;
        long bytes = 0;
        while (err != ENOBUFS) {
            int sp[2];
            if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) != 0) {
                _exit(11);
            }
            setsockopt(sp[0], SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
            while (send(sp[0], buf, sizeof(buf), MSG_DONTWAIT) == (ssize_t)sizeof(buf)) {
                bytes += (long)sizeof(buf);
            }
            err = errno;
        }
        long ram = sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE);
        printf("  uid 1000 queued %ld KiB before ENOBUFS (memory %ld KiB)\n", bytes / 1024, ram / 1024);
        _exit(bytes > ram / 8 ? 12 : 0);
    }
    int st;
    waitpid(c, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

// With descriptors in flight anywhere, every system call on any Unix socket ran the collector
// over all of them: unrelated round trips took hundreds of milliseconds.
static void test_unix_gc_cost(void)
{
    int keep[2], pp[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, keep) == 0 && pipe(pp) == 0);
    int big = 1 << 20;
    setsockopt(keep[0], SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
    int fds[253];
    for (int i = 0; i < 253; i++) {
        fds[i] = pp[0];
    }
    long sent = 0;
    while (sent < 20000) {
        char cbuf[CMSG_SPACE(sizeof(fds))];
        struct iovec iov = {"x", 1};
        struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(fds));
        memcpy(CMSG_DATA(cm), fds, sizeof(fds));
        if (sendmsg(keep[0], &mh, MSG_DONTWAIT) < 0) {
            break;
        }
        sent += 253;
    }
    CHECK(sent >= 20000);
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    double worst = 0, sum = 0;
    for (int i = 0; i < 50; i++) {
        double t = now();
        char ch = 'x';
        CHECK(write(sp[0], &ch, 1) == 1 && read(sp[1], &ch, 1) == 1);
        double d = now() - t;
        sum += d;
        worst = d > worst ? d : worst;
    }
    printf("  %ld descriptors in flight: write+read mean %.2f ms, worst %.1f ms\n", sent, sum * 1000 / 50, worst * 1000);
    CHECK(sum / 50 < 0.005);
    int fds2[] = {keep[0], keep[1], pp[0], pp[1], sp[0], sp[1]};
    for (size_t i = 0; i < sizeof(fds2) / sizeof(fds2[0]); i++) {
        close(fds2[i]);
    }
}

// Freed kernel heap went back to the page allocator: full Unix datagram queues and pipes, closed,
// leave the heap (Slab in /proc/meminfo) about where it was.
static void test_heap_return(void)
{
    enum { PAIRS = 64 };
    static char buf[4096];
    int sv[PAIRS][2], pp[PAIRS][2];
    long before = meminfo_kb("Slab:");
    for (int i = 0; i < PAIRS; i++) {
        CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv[i]) == 0);
        for (int k = 0; k < 2000 && send(sv[i][0], buf, 1500, MSG_DONTWAIT) > 0; k++) {
        }
        CHECK(pipe(pp[i]) == 0);
        fcntl(pp[i][1], F_SETFL, O_NONBLOCK);
        while (write(pp[i][1], buf, sizeof(buf)) > 0) {
        }
    }
    long full = meminfo_kb("Slab:");
    for (int i = 0; i < PAIRS; i++) {
        close(sv[i][0]);
        close(sv[i][1]);
        close(pp[i][0]);
        close(pp[i][1]);
    }
    usleep(100000);
    long after = meminfo_kb("Slab:");
    printf("  kernel heap %ld kB, %ld kB with full queues, %ld kB after closing\n", before, full, after);
    CHECK(before >= 0 && full - before > 2048);
    CHECK(after - before < (full - before) / 4);
}

// Waiters on one file's lock were woken by every lock change on any file: lock and unlock on
// another file were 30 times slower with 128 of them.
static double lock_pairs_time(const char *path, int pairs)
{
    int fd = open(path, O_RDWR | O_CREAT, 0666);
    double t = now();
    for (int i = 0; i < pairs; i++) {
        struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 10};
        fcntl(fd, F_SETLK, &l);
        l.l_type = F_UNLCK;
        fcntl(fd, F_SETLK, &l);
    }
    t = now() - t;
    close(fd);
    return t;
}

static void test_lock_herd(void)
{
    enum { WAITERS = 64, PAIRS = 5000 };
    double alone = lock_pairs_time("/tmp/regress.herd_b", PAIRS);
    int fd = open("/tmp/regress.herd_a", O_RDWR | O_CREAT, 0666);
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(fcntl(fd, F_SETLK, &l) == 0);
    pid_t kids[WAITERS];
    for (int i = 0; i < WAITERS; i++) {
        if ((kids[i] = fork()) == 0) {
            int f = open("/tmp/regress.herd_a", O_RDWR);
            struct flock w = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
            fcntl(f, F_SETLKW, &w);
            _exit(0);
        }
    }
    usleep(300000);
    double herd = lock_pairs_time("/tmp/regress.herd_b", PAIRS);
    printf("  %d lock pairs: %.1f ms alone, %.1f ms beside %d waiters on another file\n", PAIRS, alone * 1000,
           herd * 1000, WAITERS);
    CHECK(herd < alone * 3 + 0.05);
    l.l_type = F_UNLCK;
    fcntl(fd, F_SETLK, &l); // The waiters take it in turn and exit
    for (int i = 0; i < WAITERS; i++) {
        int st;
        CHECK(waitpid(kids[i], &st, 0) == kids[i] && WIFEXITED(st));
    }
    close(fd);
}

// Under memory pressure a program in the background band is suspended and paged out rather than
// killed, and resumes once memory is back (Phase 27 decision 3).
static long mempressure(const char *key)
{
    FILE *f = fopen("/proc/vos/mempressure", "r");
    char line[128];
    long v = -1;
    size_t kl = strlen(key);
    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, kl) == 0) {
            v = atol(line + kl);
            break;
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

static void test_suspend_background(void)
{
    long total_kb = meminfo_kb("MemTotal:");
    size_t bmb = (size_t)(total_kb * 3 / 10 / 1024), fmb = (size_t)(total_kb * 3 / 4 / 1024);
    volatile long *counter = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    counter[0] = counter[1] = 0;
    long suspends = mempressure("suspends=");
    pid_t b = fork();
    if (b == 0) {
        syscall(512, 0L, 1L); // qos_set(0, QOS_BACKGROUND)
        size_t words = (bmb << 20) / sizeof(uint64_t);
        uint64_t *m = mmap(NULL, bmb << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (size_t i = 0; i < words; i++) {
            m[i] = (i >> 9) * 0x9e3779b97f4a7c15ULL;
        }
        for (;;) {
            for (size_t i = 0; i < words; i += 512) {
                if (m[i] != (i >> 9) * 0x9e3779b97f4a7c15ULL) {
                    counter[1] = 1;
                }
            }
            counter[0]++;
            usleep(20000);
        }
    }
    while (counter[0] == 0) {
        usleep(10000);
    }
    pid_t f = fork();
    if (f == 0) {
        uint64_t x = 88172645463325252ULL;
        for (size_t mb = 0; mb < fmb; mb += 8) { // Shared memory: neither committed nor compressed
            uint8_t *m = mmap(NULL, 8 << 20, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) {
                _exit(3);
            }
            for (size_t off = 0; off < (8 << 20); off += 8) {
                x ^= x << 13;
                x ^= x >> 7;
                x ^= x << 17;
                *(uint64_t *)(m + off) = x;
            }
        }
        sleep(1);
        _exit(0);
    }
    int st = 0;
    CHECK(waitpid(f, &st, 0) == f);
    bool f_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    long c = counter[0];
    double t = now();
    while (counter[0] == c && now() - t < 10) {
        usleep(50000);
    }
    double resumed = now() - t;
    bool b_alive = waitpid(b, &st, WNOHANG) == 0;
    printf("  background program of %zu MB beside %zu MB of shared memory: suspended %ld time(s), %s, resumed %.1f s "
           "after the memory was freed\n",
           bmb, fmb, mempressure("suspends=") - suspends, b_alive ? "alive" : "killed", resumed);
    CHECK(f_ok);
    CHECK(b_alive);
    CHECK(mempressure("suspends=") > suspends);
    CHECK(resumed < 5);
    CHECK(counter[1] == 0);
    kill(b, SIGKILL);
    waitpid(b, NULL, 0);
    munmap((void *)counter, 4096);
}

// Shell tests: a pipe held 16 KiB, but bash writes a here-document of up to 64 KiB (the capacity
// it measured on the build machine) into a pipe before it starts the reader, and hung forever.
static void test_pipe_capacity(void)
{
    static char buf[4096];
    int pp[2];
    CHECK(pipe(pp) == 0);
    fcntl(pp[1], F_SETFL, O_NONBLOCK);
    long total = 0;
    ssize_t n;
    while ((n = write(pp[1], buf, sizeof(buf))) > 0) {
        total += n;
    }
    CHECK(n == -1 && errno == EAGAIN);
    printf("  pipe holds %ld bytes\n", total);
    CHECK(total == 65536);
    // Reading some makes room again, and the data comes back in order
    char got[100];
    CHECK(read(pp[0], got, sizeof(got)) == (ssize_t)sizeof(got));
    CHECK(write(pp[1], "x", 1) == 1);
    close(pp[0]);
    close(pp[1]);
    // A blocking write of 60000 bytes with nobody reading yet completes
    CHECK(pipe(pp) == 0);
    static char big[60000];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (char)(i * 7);
    }
    pid_t pid = fork();
    if (pid == 0) {
        alarm(20);
        _exit(write(pp[1], big, sizeof(big)) == (ssize_t)sizeof(big) ? 0 : 1);
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    static char back[60000];
    size_t off = 0;
    close(pp[1]);
    while ((n = read(pp[0], back + off, sizeof(back) - off)) > 0) {
        off += (size_t)n;
    }
    CHECK(off == sizeof(big) && memcmp(big, back, sizeof(big)) == 0);
    close(pp[0]);
}

static volatile sig_atomic_t xcpu_count;
static void on_xcpu(int sig)
{
    (void)sig;
    xcpu_count++;
}

// Shell tests: RLIMIT_CPU was kept but never enforced, so `ulimit -t` had no effect.
static void test_rlimit_cpu(void)
{
    // SIGXCPU at the soft limit and again a second later
    pid_t pid = fork();
    if (pid == 0) {
        alarm(60);
        signal(SIGXCPU, on_xcpu);
        struct rlimit r = {1, 10};
        setrlimit(RLIMIT_CPU, &r);
        volatile unsigned long spin = 0;
        while (xcpu_count < 2) {
            spin++;
        }
        _exit(42);
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42);
    // SIGKILL at the hard limit, even with SIGXCPU ignored
    pid = fork();
    if (pid == 0) {
        alarm(60);
        signal(SIGXCPU, SIG_IGN);
        struct rlimit r = {1, 2};
        setrlimit(RLIMIT_CPU, &r);
        volatile unsigned long spin = 0;
        for (;;) {
            spin++;
        }
    }
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    // Without a limit, nothing happens
    struct rlimit r;
    CHECK(getrlimit(RLIMIT_CPU, &r) == 0 && r.rlim_cur == RLIM_INFINITY);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    static const struct {
        const char *name;
        void (*run)(void);
        bool root;
    } tests[] = {
        {"opath", test_opath_setfl, false},      {"procfs", test_procfs_links, false},
        {"devfd", test_devfd_node, false},       {"pi_readonly", test_pi_readonly, false},
        {"pi", test_pi_contention, false},       {"reclaim", test_reclaim_under_reader, false},
        {"reap", test_reap_killed_threads, false},
        {"reclaim_mapped", test_reclaim_mapped, false},
        {"connect_backlog", test_connect_backlog, false}, {"udp_large", test_udp_large, false},
        {"pty_open_close", test_pty_open_close, false}, {"lock_exec", test_lock_exec, false},
        {"lock_deadlock", test_lock_deadlock, false}, {"unix_gc_cost", test_unix_gc_cost, false},
        {"heap_return", test_heap_return, false}, {"lock_herd", test_lock_herd, false},
        {"suspend_background", test_suspend_background, false},
        {"pipe_capacity", test_pipe_capacity, false}, {"rlimit_cpu", test_rlimit_cpu, false},
        {"pty_reserve", test_pty_reserve, true}, {"unix_limits", test_unix_limits, true},
        {"inversion", test_inversion, true},     {"rt_throttle", test_rt_throttle, true},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) {
            continue; // `regress_test NAME` runs one
        }
        if (!tests[i].root || getuid() == 0) {
            tests[i].run();
        }
    }
    printf("[TEST] regress_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
