// FILE: user/apps/kernel_test.c
// Regression tests for signals, FPU context, faults, job control, blocking I/O, and spawning.
// Usage: kernel_test [case]; `kernel_test spin|hold` are helpers for interactive tests.

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <mqueue.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/personality.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

extern char **environ;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("  %s:%d: %s (errno=%d)\n", __func__, __LINE__, #cond, errno);      \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

static volatile sig_atomic_t hits;
static void count(int sig) { (void)sig; hits++; }

static void on_signal(int sig, void (*fn)(int), int flags)
{
    struct sigaction sa = {.sa_handler = fn, .sa_flags = flags};
    sigaction(sig, &sa, NULL);
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void nap(int ms)
{
    struct timespec ts = {ms / 1000, ms % 1000 * 1000000L};
    nanosleep(&ts, NULL);
}

static int wait_status(pid_t pid)
{
    int st = -1;
    return waitpid(pid, &st, 0) == pid ? st : -1;
}

// Blocking a signal must hold exactly that signal until it is unblocked.
static int t_mask(void)
{
    const int sigs[] = {SIGCHLD, SIGUSR1, SIGUSR2, SIGTERM, SIGRTMAX};
    for (size_t i = 0; i < sizeof(sigs) / sizeof(*sigs); i++) {
        sigset_t set, old, pend;
        on_signal(sigs[i], count, 0);
        sigemptyset(&set);
        sigaddset(&set, sigs[i]);
        CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);
        hits = 0;
        CHECK(kill(getpid(), sigs[i]) == 0);
        CHECK(hits == 0);
        CHECK(sigpending(&pend) == 0 && sigismember(&pend, sigs[i]) == 1);
        CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
        CHECK(hits == 1);
        signal(sigs[i], SIG_DFL);
    }
    return 0;
}

static double fp_work(double seed, int rounds)
{
    double a = seed, b = seed * 1.5, c = 0.25, acc = 0;
    for (int i = 0; i < rounds; i++) {
        a = a * 1.0000001 + c;
        b = b * 0.9999999 - c;
        acc += a * b;
    }
    return acc;
}

// Processes and signal handlers doing FP work must not disturb each other's registers.
static void fp_handler(int sig) { (void)sig; volatile double d = fp_work(9.0, 50); (void)d; hits++; }
static int t_fpu(void)
{
    enum { N = 6, ROUNDS = 3000000 };
    double expect[N];
    for (int i = 0; i < N; i++) {
        expect[i] = fp_work(i + 1.0, ROUNDS);
    }
    pid_t pids[N];
    for (int i = 0; i < N; i++) {
        if ((pids[i] = fork()) == 0) {
            on_signal(SIGALRM, fp_handler, SA_RESTART);
            struct itimerval tv = {{0, 10000}, {0, 10000}};
            setitimer(ITIMER_REAL, &tv, NULL);
            _exit(fp_work(i + 1.0, ROUNDS) == expect[i] ? 0 : 1);
        }
    }
    int bad = 0;
    for (int i = 0; i < N; i++) {
        bad += wait_status(pids[i]) != 0;
    }
    CHECK(bad == 0);
    return 0;
}

// The few places that depend on the architecture
#if defined(__aarch64__)
#define UC_PC(ctx) ((ctx)->uc_mcontext.pc)
#define STORE_ZERO_TO(addr) __asm__ volatile("str xzr, [%0]" ::"r"(addr) : "memory")
#define REGSET_WORDS 34 // user_pt_regs: x0..x30, sp, pc, pstate
#define REG_PC_IDX 32
#define REG_NR_IDX 8
#define REG_RET_IDX 0
#elif defined(__riscv)
#define UC_PC(ctx) ((ctx)->uc_mcontext.__gregs[REG_PC])
#define STORE_ZERO_TO(addr) __asm__ volatile(".option push\n.option norvc\nsd zero, 0(%0)\n.option pop" ::"r"(addr) : "memory")
#define REGSET_WORDS 32 // pc, x1..x31
#define REG_PC_IDX 0
#define REG_NR_IDX 17 // a7
#define REG_RET_IDX 10 // a0
#endif

static void *volatile fault_addr;
static volatile sig_atomic_t fault_code;
static void on_segv(int sig, siginfo_t *si, void *uc)
{
    ucontext_t *ctx = (ucontext_t *)uc;
    fault_addr = si->si_addr;
    fault_code = si->si_code;
    hits = sig;
    UC_PC(ctx) += 4; // Skip the faulting store
}
static int recurse(volatile char *p, int depth)
{
    volatile char buf[4096];
    buf[0] = *p;
    return depth == 0 ? 0 : recurse(buf, depth - 1) + buf[0];
}
static void on_overflow(int sig) { (void)sig; _exit(42); }

// Faults kill only the offending process, or run its handler with accurate siginfo.
static int t_fault(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        *(volatile int *)8 = 1;
        _exit(0);
    }
    int st = wait_status(pid);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);

    if ((pid = fork()) == 0) {
        __asm__ volatile(".word 0");
        _exit(0);
    }
    st = wait_status(pid);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGILL);

    struct sigaction sa = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO};
    CHECK(sigaction(SIGSEGV, &sa, NULL) == 0);
    hits = 0;
    STORE_ZERO_TO(0x1230UL);
    CHECK(hits == SIGSEGV && fault_addr == (void *)0x1230 && fault_code == SEGV_MAPERR);
    signal(SIGSEGV, SIG_DFL);

    // Stack overflow is recoverable only on an alternate stack.
    if ((pid = fork()) == 0) {
        stack_t ss = {.ss_sp = malloc(SIGSTKSZ), .ss_size = SIGSTKSZ};
        sigaltstack(&ss, NULL);
        on_signal(SIGSEGV, on_overflow, SA_ONSTACK);
        char c = 0;
        _exit(recurse(&c, 100000));
    }
    st = wait_status(pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 42);
    return 0;
}

static int t_status(void)
{
    const int codes[] = {0, 1, 127, 130, 143, 191, 255};
    for (size_t i = 0; i < sizeof(codes) / sizeof(*codes); i++) {
        pid_t pid = fork();
        if (pid == 0) {
            _exit(codes[i]);
        }
        int st = wait_status(pid);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == codes[i]);
    }
    pid_t pid = fork();
    if (pid == 0) {
        for (;;) pause();
    }
    kill(pid, SIGTERM);
    int st = wait_status(pid);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    return 0;
}

static int t_interrupt(void)
{
    int p[2];
    char c;
    CHECK(pipe(p) == 0);
    // Without SA_RESTART a blocked read fails with EINTR.
    on_signal(SIGALRM, count, 0);
    struct itimerval once = {{0, 0}, {0, 50000}};
    hits = 0;
    setitimer(ITIMER_REAL, &once, NULL);
    CHECK(read(p[0], &c, 1) == -1 && errno == EINTR && hits == 1);
    // With SA_RESTART it resumes and returns data.
    on_signal(SIGALRM, count, SA_RESTART);
    pid_t pid = fork();
    if (pid == 0) {
        nap(150);
        _exit(write(p[1], "x", 1) == 1 ? 0 : 1);
    }
    setitimer(ITIMER_REAL, &once, NULL);
    CHECK(read(p[0], &c, 1) == 1 && c == 'x' && hits == 2);
    CHECK(wait_status(pid) == 0);
    // sigsuspend atomically swaps the mask and always reports EINTR.
    sigset_t block, none;
    sigemptyset(&none);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    on_signal(SIGUSR1, count, SA_RESTART);
    sigprocmask(SIG_BLOCK, &block, NULL);
    kill(getpid(), SIGUSR1);
    hits = 0;
    CHECK(sigsuspend(&none) == -1 && errno == EINTR && hits == 1);
    kill(getpid(), SIGUSR1);
    CHECK(hits == 1); // Blocked again
    siginfo_t si;
    CHECK(sigwaitinfo(&block, &si) == SIGUSR1 && si.si_pid == getpid());
    struct timespec shortly = {0, 20000000};
    CHECK(sigtimedwait(&block, NULL, &shortly) == -1 && errno == EAGAIN);
    sigprocmask(SIG_UNBLOCK, &block, NULL);
    // O_NONBLOCK and poll timeouts.
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    CHECK(read(p[0], &c, 1) == -1 && errno == EAGAIN);
    struct pollfd pf = {.fd = p[0], .events = POLLIN};
    double t0 = now();
    CHECK(poll(&pf, 1, 100) == 0);
    CHECK(now() - t0 >= 0.09 && now() - t0 < 1.0);
    close(p[1]);
    CHECK(poll(&pf, 1, 1000) == 1 && (pf.revents & POLLHUP));
    close(p[0]);
    return 0;
}

static int t_pipe(void)
{
    int p[2];
    CHECK(pipe(p) == 0);
    // A short read must return immediately even if its size is a buffer multiple.
    char buf[8192] = {0};
    CHECK(write(p[1], buf, 1024) == 1024 && read(p[0], buf, 4096) == 1024);
    close(p[0]);
    on_signal(SIGPIPE, count, 0);
    hits = 0;
    CHECK(write(p[1], buf, 1) == -1 && errno == EPIPE && hits == 1);
    close(p[1]);
    signal(SIGPIPE, SIG_DFL);
    // An endless writer dies from SIGPIPE once its reader goes away.
    CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        for (;;) (void)!write(p[1], buf, sizeof(buf));
    }
    close(p[1]);
    CHECK(read(p[0], buf, 100) > 0);
    close(p[0]);
    int st = wait_status(pid);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE);
    return 0;
}

static void on_chld(int sig) { (void)sig; hits++; }
static int t_jobs(void)
{
    on_signal(SIGCHLD, on_chld, SA_RESTART);
    hits = 0;
    pid_t pid = fork();
    if (pid == 0) {
        nap(200);
        _exit(7);
    }
    nap(20);
    int st = 0;
    CHECK(kill(pid, SIGSTOP) == 0);
    CHECK(waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    CHECK(waitpid(pid, &st, WNOHANG | WUNTRACED) == 0);
    CHECK(kill(pid, SIGCONT) == 0);
    CHECK(waitpid(pid, &st, WCONTINUED) == pid && WIFCONTINUED(st));
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 7);
    CHECK(hits >= 3);
    // A stopped process can still be killed.
    if ((pid = fork()) == 0) {
        for (;;) pause();
    }
    kill(pid, SIGSTOP);
    CHECK(waitpid(pid, &st, WUNTRACED) == pid);
    kill(pid, SIGKILL);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    signal(SIGCHLD, SIG_DFL);
    return 0;
}

static void *idle_thread(void *arg) { for (;;) pause(); return arg; }
static void *quick_thread(void *arg) { return arg; }
static int t_threads(void)
{
    // Churn through threads: exited stacks and slots must be recycled safely.
    for (int i = 0; i < 300; i++) {
        pthread_t t[4];
        for (int k = 0; k < 4; k++) CHECK(pthread_create(&t[k], NULL, quick_thread, NULL) == 0);
        for (int k = 0; k < 4; k++) CHECK(pthread_join(t[k], NULL) == 0);
    }
    // kill() delivers a process signal exactly once, whatever the thread count.
    pthread_t idle[3];
    for (int k = 0; k < 3; k++) CHECK(pthread_create(&idle[k], NULL, idle_thread, NULL) == 0);
    on_signal(SIGUSR2, count, 0);
    hits = 0;
    kill(getpid(), SIGUSR2);
    nap(50);
    CHECK(hits == 1);
    // execve() and exit() from a multithreaded process.
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t t;
        pthread_create(&t, NULL, idle_thread, NULL);
        execl("/usr/vos/bin/kernel_test", "kernel_test", "exit9", NULL);
        _exit(1);
    }
    int st = wait_status(pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 9);
    return 0;
}

static int t_spawn(void)
{
    // posix_spawn's child shares memory in musl; its descriptors must stay private.
    int p[2];
    CHECK(pipe(p) == 0);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_addclose(&fa, p[0]);
    pid_t pid;
    char *argv[] = {"calc", "20", "+", "22", NULL};
    CHECK(posix_spawn(&pid, "/usr/vos/bin/calc", &fa, NULL, argv, environ) == 0);
    close(p[1]);
    char buf[16] = {0};
    CHECK(read(p[0], buf, sizeof(buf) - 1) > 0 && strncmp(buf, "42", 2) == 0);
    CHECK(wait_status(pid) == 0);
    close(p[0]);
    CHECK(posix_spawn(&pid, "/bin/missing", NULL, NULL, argv, environ) == ENOENT);
    // Orphans are reaped, so process slots do not run out.
    for (int i = 0; i < 100; i++) {
        if ((pid = fork()) == 0) {
            if (fork() == 0) _exit(0);
            _exit(0);
        }
        CHECK(pid > 0 && wait_status(pid) == 0);
    }
    return 0;
}

static int t_tcp(void)
{
    enum { TOTAL = 200000 };
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(19100)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(srv, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(srv, 4) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        int c = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) _exit(1);
        static unsigned char data[TOTAL];
        for (int i = 0; i < TOTAL; i++) data[i] = (unsigned char)(i * 7 + (i >> 8));
        for (int off = 0; off < TOTAL;) {
            ssize_t n = write(c, data + off, (size_t)(TOTAL - off));
            if (n <= 0) _exit(2);
            off += (int)n;
        }
        shutdown(c, SHUT_WR);
        char ok = 0;
        _exit(read(c, &ok, 1) == 1 && ok == 'k' ? 0 : 3); // Half-close keeps the other direction
    }
    int c = accept(srv, NULL, NULL);
    CHECK(c >= 0);
    int got = 0, bad = 0;
    unsigned char buf[3000];
    ssize_t n;
    while ((n = read(c, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++, got++) bad += buf[i] != (unsigned char)(got * 7 + (got >> 8));
        if (got < 20000) nap(1); // Let the sender fill the window
    }
    CHECK(got == TOTAL && bad == 0);
    CHECK(write(c, "k", 1) == 1);
    CHECK(wait_status(pid) == 0);
    close(c);
    close(srv);
    return 0;
}

static int set_loss(int permille)
{
    FILE *f = fopen("/proc/net/vos_loss", "w");
    if (!f) return -1;
    fprintf(f, "%d\n", permille);
    return fclose(f);
}

// Bulk data through QEMU's echo service (10.0.2.100:7) with segments lost both ways: the
// stack must retransmit, reassemble, and close cleanly. Then a refused connection.
static int t_tcpnet(void)
{
    static const struct { int loss, bytes; } runs[] = {{0, 2 << 20}, {20, 128 << 10}, {50, 64 << 10}};
    double t0 = now();
    uint16_t last_port = 0;
    for (int k = 0; k < 3; k++) {
        CHECK(set_loss(runs[k].loss) == 0);
        int total = runs[k].bytes;
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(7)};
        a.sin_addr.s_addr = htonl(0x0a000264);
        CHECK(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
        pid_t pid = fork();
        if (pid == 0) {
            unsigned char chunk[8192];
            for (int off = 0; off < total;) {
                int n = total - off < (int)sizeof(chunk) ? total - off : (int)sizeof(chunk);
                for (int i = 0; i < n; i++) chunk[i] = (unsigned char)((off + i) * 13 + k + ((off + i) >> 9));
                if (write(fd, chunk, (size_t)n) != n) _exit(2);
                off += n;
            }
            _exit(shutdown(fd, SHUT_WR) == 0 ? 0 : 3);
        }
        int got = 0, bad = 0;
        unsigned char buf[4096];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            for (ssize_t i = 0; i < n; i++, got++) bad += buf[i] != (unsigned char)(got * 13 + k + (got >> 9));
        }
        if (got != total || bad) printf("    loss=%d got=%d of %d bad=%d n=%zd errno=%d\n", runs[k].loss, got, total, bad, n, errno);
        CHECK(got == total && bad == 0);
        CHECK(wait_status(pid) == 0);
        struct sockaddr_in me;
        socklen_t me_len = sizeof(me);
        CHECK(getsockname(fd, (struct sockaddr *)&me, &me_len) == 0);
        last_port = me.sin_port;
        close(fd);
        if (getenv("TCPNET_VERBOSE")) printf("    loss=%d bytes=%d %.2fs\n", runs[k].loss, total, now() - t0);
        t0 = now();
    }
    CHECK(set_loss(0) == 0);
    // Our side closed first, so the connections linger in TIME_WAIT (state 06).
    FILE *f = fopen("/proc/net/tcp", "r");
    CHECK(f != NULL);
    char line[256];
    int time_wait = 0;
    while (fgets(line, sizeof(line), f)) time_wait += strstr(line, ":0007 06 ") != NULL;
    fclose(f);
    CHECK(time_wait == 3);
    // A port held by a connection in TIME_WAIT is free only with SO_REUSEADDR.
    struct sockaddr_in any = {.sin_family = AF_INET, .sin_port = last_port};
    int b1 = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    CHECK(bind(b1, (struct sockaddr *)&any, sizeof(any)) == -1 && errno == EADDRINUSE);
    CHECK(setsockopt(b1, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    CHECK(bind(b1, (struct sockaddr *)&any, sizeof(any)) == 0);
    close(b1);
    // SO_LINGER with no time resets the connection instead of entering TIME_WAIT.
    int lf = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in echo = {.sin_family = AF_INET, .sin_port = htons(7)};
    echo.sin_addr.s_addr = htonl(0x0a000264);
    struct linger lg = {1, 0};
    CHECK(connect(lf, (struct sockaddr *)&echo, sizeof(echo)) == 0 && write(lf, "x", 1) == 1);
    CHECK(setsockopt(lf, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) == 0);
    close(lf);
    f = fopen("/proc/net/tcp", "r");
    int conns = 0;
    while (fgets(line, sizeof(line), f)) conns += strstr(line, ":0007 ") != NULL;
    fclose(f);
    CHECK(conns == 3);
    // The host refuses port 1, and SLIRP passes that on as a reset.
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in r = {.sin_family = AF_INET, .sin_port = htons(1)};
    r.sin_addr.s_addr = htonl(0x0a000202);
    CHECK(connect(fd, (struct sockaddr *)&r, sizeof(r)) == -1 && errno == ECONNREFUSED);
    close(fd);
    return 0;
}

// Sleeping must not consume CPU, and the wall clock must be plausible.
static int t_time(void)
{
    CHECK(time(NULL) > 1700000000);
    struct rusage r0, r1;
    getrusage(RUSAGE_SELF, &r0);
    double t0 = now();
    nap(300);
    double dt = now() - t0;
    getrusage(RUSAGE_SELF, &r1);
    CHECK(dt >= 0.3 && dt < 1.0);
    long cpu_us = (r1.ru_utime.tv_sec - r0.ru_utime.tv_sec) * 1000000L + r1.ru_utime.tv_usec - r0.ru_utime.tv_usec;
    CHECK(cpu_us < 100000);
    return 0;
}

// User code must not be able to map over or reach kernel memory.
static int t_protect(void)
{
    CHECK(mmap((void *)0x80200000UL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED);
    pid_t pid = fork();
    if (pid == 0) {
        _exit(*(volatile char *)0x80200000UL);
    }
    int st = wait_status(pid);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    return 0;
}

// membarrier(2): commands and their registration rules, and two threads issuing barriers at the
// same time while a third one runs, which must not deadlock.
static long membarrier(int cmd, unsigned flags) { return syscall(SYS_membarrier, cmd, flags, 0); }

static volatile int barrier_stop;

static void *barrier_spin(void *arg)
{
    (void)arg;
    while (!barrier_stop) {}
    return NULL;
}

static void *barrier_loop(void *arg)
{
    long failures = 0;
    for (int i = 0; i < 2000; i++) failures += membarrier(arg ? 1 << 3 : 1 << 0, 0) != 0;
    return (void *)failures;
}

static int t_membarrier(void)
{
    long mask = membarrier(0, 0);
    CHECK(mask > 0 && (mask & 0x7f) == 0x7f && !(mask & (1 << 7)));
    CHECK(membarrier(1 << 0, 0) == 0 && membarrier(1 << 1, 0) == 0);
    errno = 0;
    CHECK(membarrier(1 << 3, 0) == -1 && errno == EPERM);
    CHECK(membarrier(1 << 9, 0) == 0);
    CHECK(membarrier(1 << 4, 0) == 0 && membarrier(1 << 3, 0) == 0);
    CHECK(membarrier(1 << 9, 0) == 1 << 4);
    errno = 0;
    CHECK(membarrier(1 << 5, 0) == -1 && errno == EPERM);
    CHECK(membarrier(1 << 6, 0) == 0 && membarrier(1 << 5, 0) == 0);
    errno = 0;
    CHECK(membarrier(1 << 0, 1) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(membarrier(1 << 7, 0) == -1 && errno == EINVAL); // No rseq
    errno = 0;
    CHECK(membarrier(3, 0) == -1 && errno == EINVAL);

    pthread_t spin, a, b;
    void *fa, *fb;
    barrier_stop = 0;
    CHECK(pthread_create(&spin, NULL, barrier_spin, NULL) == 0);
    CHECK(pthread_create(&a, NULL, barrier_loop, NULL) == 0);
    CHECK(pthread_create(&b, NULL, barrier_loop, (void *)1) == 0);
    CHECK(pthread_join(a, &fa) == 0 && pthread_join(b, &fb) == 0);
    barrier_stop = 1;
    CHECK(pthread_join(spin, NULL) == 0);
    CHECK(fa == NULL && fb == NULL);
    return 0;
}

static int t_capacity(void)
{
    // Descriptor tables grow to RLIMIT_NOFILE: 1024 by default, up to 4096.
    struct rlimit rl, old;
    CHECK(getrlimit(RLIMIT_NOFILE, &old) == 0 && old.rlim_cur == 1024 && old.rlim_max == 4096);
    rl.rlim_cur = 4097;
    rl.rlim_max = 4097;
    CHECK(setrlimit(RLIMIT_NOFILE, &rl) == -1 && errno == EPERM);
    rl.rlim_cur = 4096;
    rl.rlim_max = 4096;
    CHECK(setrlimit(RLIMIT_NOFILE, &rl) == 0);
    int null = open("/dev/null", O_RDONLY);
    CHECK(null >= 0);
    int opened = 0;
    while (open("/dev/null", O_RDONLY) >= 0) opened++;
    CHECK(errno == EMFILE && opened > 4000 && opened < 4096);
    for (int fd = 4095; fd > null; fd--) close(fd);
    CHECK(dup2(null, 4095) == 4095 && dup2(null, 4096) == -1 && errno == EBADF);
    CHECK(fcntl(null, F_DUPFD, 3000) == 3000);
    char link[32];
    // Descriptors of devices other than terminals read as /dev/fd/N.
    CHECK(readlink("/proc/self/fd/4095", link, sizeof(link)) == 12 && memcmp(link, "/dev/fd/4095", 12) == 0);
    int viafd = open("/dev/fd/3000", O_RDONLY);
    CHECK(viafd >= 0);
    close(viafd);

    // select() and poll() on high descriptors.
    int p[2];
    CHECK(pipe(p) == 0 && write(p[1], "x", 1) == 1);
    CHECK(dup2(p[0], 1000) == 1000 && dup2(p[0], 4000) == 4000);
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(1000, &rd);
    struct timeval tv = {0, 0};
    CHECK(select(1001, &rd, NULL, NULL, &tv) == 1 && FD_ISSET(1000, &rd));
    struct pollfd pfd = {.fd = 4000, .events = POLLIN};
    CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN));
    for (int fd = 4095; fd > 2; fd--) close(fd);
    CHECK(setrlimit(RLIMIT_NOFILE, &old) == 0 && open("/dev/null", O_RDONLY) == 3);
    close(3);

    // Hundreds of processes at once, beyond the old table of 64.
    enum { N = 300 };
    static pid_t kids[N];
    CHECK(pipe(p) == 0);
    for (int i = 0; i < N; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            char c;
            close(p[1]);
            _exit(read(p[0], &c, 1) == 0 ? 0 : 1);
        }
        CHECK(kids[i] > 0);
    }
    close(p[0]);
    close(p[1]);
    for (int i = 0; i < N; i++) CHECK(wait_status(kids[i]) == 0);
    return 0;
}

static int ep_wait(int ep, struct epoll_event *ev, int max, int ms)
{
    int n;
    do n = epoll_wait(ep, ev, max, ms); while (n < 0 && errno == EINTR && ms != -2);
    return n;
}

static void on_alarm(int sig) { (void)sig; hits++; }

static int t_epoll(void)
{
    struct epoll_event ev, out[64];
    CHECK(epoll_create1(12345) == -1 && errno == EINVAL);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0 && (fcntl(ep, F_GETFD) & FD_CLOEXEC));
    int a[2], b[2], c[2];
    CHECK(pipe(a) == 0 && pipe(b) == 0 && pipe(c) == 0);

    // Level-triggered: reported while data is there.
    ev.events = EPOLLIN;
    ev.data.u64 = 0x1122334455667788ULL;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, a[0], &ev) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, a[0], &ev) == -1 && errno == EEXIST);
    CHECK(epoll_wait(ep, out, 64, 0) == 0);
    CHECK(write(a[1], "xy", 2) == 2);
    CHECK(epoll_wait(ep, out, 64, 0) == 1 && out[0].events == EPOLLIN && out[0].data.u64 == 0x1122334455667788ULL);
    CHECK(epoll_wait(ep, out, 64, 0) == 1);
    char buf[64];
    CHECK(read(a[0], buf, sizeof(buf)) == 2 && epoll_wait(ep, out, 64, 0) == 0);

    // Edge-triggered: once per change, including readiness present when it is added.
    CHECK(write(b[1], "1", 1) == 1);
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = b[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, b[0], &ev) == 0);
    CHECK(epoll_wait(ep, out, 64, 0) == 1 && out[0].data.fd == b[0]);
    CHECK(epoll_wait(ep, out, 64, 0) == 0);
    CHECK(write(b[1], "2", 1) == 1);
    CHECK(epoll_wait(ep, out, 64, 0) == 1 && out[0].data.fd == b[0]);
    CHECK(read(b[0], buf, sizeof(buf)) == 2 && epoll_wait(ep, out, 64, 0) == 0);

    // One-shot: disabled after one report until EPOLL_CTL_MOD.
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.fd = c[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, c[0], &ev) == 0);
    CHECK(write(c[1], "z", 1) == 1);
    CHECK(epoll_wait(ep, out, 64, 0) == 1 && out[0].data.fd == c[0]);
    CHECK(epoll_wait(ep, out, 64, 0) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, c[0], &ev) == 0);
    CHECK(epoll_wait(ep, out, 64, 0) == 1);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, c[0], NULL) == 0 && epoll_wait(ep, out, 64, 0) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, c[0], NULL) == -1 && errno == ENOENT);
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, c[0], &ev) == -1 && errno == ENOENT);

    // Writable ends, hang-ups, and what cannot be added.
    ev.events = EPOLLOUT;
    ev.data.fd = c[1];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, c[1], &ev) == 0);
    CHECK(epoll_wait(ep, out, 64, 0) == 1 && out[0].events == EPOLLOUT);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, c[1], NULL) == 0);
    int file = open("/etc/passwd", O_RDONLY);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, file, &ev) == -1 && errno == EPERM);
    close(file);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ep, &ev) == -1 && errno == EINVAL);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, 999, &ev) == -1 && errno == EBADF);
    CHECK(epoll_ctl(a[0], EPOLL_CTL_ADD, c[0], &ev) == -1 && errno == EINVAL);
    ev.events = EPOLLIN;
    ev.data.fd = c[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, c[0], &ev) == 0);
    close(c[1]);
    CHECK(epoll_wait(ep, out, 64, 0) == 1 && (out[0].events & EPOLLHUP));
    // Closing the last descriptor of a file removes its item; a duplicate keeps it.
    int dup_c = dup(c[0]);
    close(c[0]);
    CHECK(epoll_wait(ep, out, 64, 0) == 1);
    close(dup_c);
    CHECK(epoll_wait(ep, out, 64, 0) == 0);
    CHECK(pipe(c) == 0);
    ev.data.fd = c[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, c[0], &ev) == 0);

    // Nested instances: readable when an item is ready, and no loops.
    int outer = epoll_create1(0);
    ev.events = EPOLLIN;
    ev.data.fd = ep;
    CHECK(epoll_ctl(outer, EPOLL_CTL_ADD, ep, &ev) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, outer, &ev) == -1 && errno == ELOOP);
    CHECK(epoll_wait(outer, out, 64, 0) == 0);
    CHECK(write(a[1], "q", 1) == 1);
    CHECK(epoll_wait(outer, out, 64, 0) == 1 && out[0].data.fd == ep);
    struct pollfd pfd = {.fd = ep, .events = POLLIN};
    CHECK(poll(&pfd, 1, 0) == 1 && pfd.revents == POLLIN);
    CHECK(read(a[0], buf, sizeof(buf)) == 1);
    close(outer);

    // Blocking: woken by another process, by a timeout, and by a signal.
    pid_t pid = fork();
    if (pid == 0) {
        nap(100);
        _exit(write(c[1], "w", 1) == 1 ? 0 : 1);
    }
    double t0 = now();
    CHECK(ep_wait(ep, out, 64, -1) == 1 && out[0].data.fd == c[0] && now() - t0 > 0.05);
    CHECK(wait_status(pid) == 0 && read(c[0], buf, sizeof(buf)) == 1);
    t0 = now();
    CHECK(epoll_wait(ep, out, 64, 80) == 0 && now() - t0 > 0.07);
    sigset_t alrm;
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    sigprocmask(SIG_UNBLOCK, &alrm, NULL); // Earlier cases may leave it blocked
    on_signal(SIGALRM, on_alarm, 0);
    struct itimerval it = {.it_value = {0, 50000}};
    CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
    CHECK(epoll_wait(ep, out, 64, -1) == -1 && errno == EINTR);
    on_signal(SIGALRM, SIG_DFL, 0);

    // Many descriptors: every ready one is reported, a few at a time in turn.
    enum { PIPES = 400 };
    static int fds[PIPES][2];
    int big = epoll_create1(0);
    for (int i = 0; i < PIPES; i++) {
        CHECK(pipe(fds[i]) == 0);
        ev.events = EPOLLIN;
        ev.data.u32 = (uint32_t)i;
        CHECK(epoll_ctl(big, EPOLL_CTL_ADD, fds[i][0], &ev) == 0);
        if (i % 8 == 0) CHECK(write(fds[i][1], "m", 1) == 1);
    }
    CHECK(epoll_wait(big, out, 64, 0) == PIPES / 8);
    static bool seen[PIPES];
    int distinct = 0;
    for (int round = 0; round < PIPES / 8 / 5; round++) {
        int n = epoll_wait(big, out, 5, 0);
        CHECK(n == 5);
        for (int i = 0; i < n; i++) {
            if (!seen[out[i].data.u32]) distinct++;
            seen[out[i].data.u32] = true;
        }
    }
    CHECK(distinct == PIPES / 8);
    for (int i = 0; i < PIPES; i++) close(fds[i][0]), close(fds[i][1]);
    CHECK(epoll_wait(big, out, 64, 0) == 0);
    close(big);
    CHECK(epoll_wait(ep, out, 0, 0) == -1 && errno == EINVAL);

    // sendfile() from a file to a pipe at an offset, and to a socket from the file position.
    int src = open("/tmp/sendfile.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(src >= 0 && write(src, "0123456789", 10) == 10);
    off_t off = 3;
    CHECK(sendfile(a[1], src, &off, 4) == 4 && off == 7 && lseek(src, 0, SEEK_CUR) == 10);
    CHECK(read(a[0], buf, sizeof(buf)) == 4 && memcmp(buf, "3456", 4) == 0);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && lseek(src, 8, SEEK_SET) == 8);
    CHECK(sendfile(sv[0], src, NULL, 100) == 2 && lseek(src, 0, SEEK_CUR) == 10);
    CHECK(read(sv[1], buf, sizeof(buf)) == 2 && memcmp(buf, "89", 2) == 0);
    CHECK(sendfile(sv[0], a[0], NULL, 1) == -1 && errno == EINVAL);
    close(sv[0]), close(sv[1]), close(src);
    unlink("/tmp/sendfile.txt");
    close(ep);
    close(a[0]), close(a[1]), close(b[0]), close(b[1]), close(c[0]), close(c[1]);
    return 0;
}

// ===== ptrace =====

static volatile long traced_word = 5;

// A child that stops itself under ptrace, then runs `body`.
static pid_t traced_child(int (*body)(void))
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        _exit(body());
    }
    return pid;
}

static int get_regs(pid_t pid, unsigned long regs[REGSET_WORDS])
{
    struct iovec iov = {regs, REGSET_WORDS * sizeof(long)};
    return ptrace(PTRACE_GETREGSET, pid, (void *)1, &iov) == 0 && iov.iov_len == REGSET_WORDS * sizeof(long) ? 0 : -1;
}

static int set_regs(pid_t pid, unsigned long regs[REGSET_WORDS])
{
    struct iovec iov = {regs, REGSET_WORDS * sizeof(long)};
    return ptrace(PTRACE_SETREGSET, pid, (void *)1, &iov);
}

static int syscalls_body(void)
{
    long r = syscall(SYS_getppid); // The tracer turns this into getpid()
    return traced_word == 42 && r == getpid() ? 7 : 1;
}

static int step_body(void)
{
    volatile int x = 0;
    for (int i = 0; i < 10; i++) {
        x += i;
    }
    return x == 45 ? 0 : 1;
}

static int exec_body(void)
{
    execl("/usr/vos/bin/kernel_test", "kernel_test", "exit9", (char *)NULL);
    return 1;
}

static int fork_body(void)
{
    pid_t g = fork();
    if (g == 0) {
        _exit(3);
    }
    return wait_status(g) == 3 << 8 ? 4 : 1;
}

static int t_ptrace(void)
{
    int st;
    unsigned long regs[REGSET_WORDS];

    // Memory, registers, and syscall stops
    pid_t pid = traced_child(syscalls_body);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    char path[64], line[128];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    FILE *f = fopen(path, "r");
    int tracer = -1;
    bool tracing_stop = false;
    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "TracerPid: %d", &tracer);
        tracing_stop |= strstr(line, "t (tracing stop)") != NULL;
    }
    if (f) fclose(f);
    CHECK(tracer == getpid() && tracing_stop);
    errno = 0;
    CHECK(ptrace(PTRACE_PEEKDATA, pid, (void *)&traced_word, 0) == 5 && errno == 0);
    CHECK(ptrace(PTRACE_POKEDATA, pid, (void *)&traced_word, (void *)42L) == 0);
    long words[2] = {0, 0};
    struct iovec mine = {words, sizeof(words)}, theirs = {(void *)&traced_word, sizeof(long)};
    CHECK(process_vm_readv(pid, &mine, 1, &theirs, 1, 0) == sizeof(long) && words[0] == 42);
    snprintf(path, sizeof(path), "/proc/%d/mem", pid);
    int mem = open(path, O_RDONLY);
    long word = 0;
    CHECK(mem >= 0 && pread(mem, &word, sizeof(word), (off_t)(uintptr_t)&traced_word) == sizeof(word) && word == 42);
    close(mem);
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    f = fopen(path, "r");
    bool maps_stack = false;
    while (f && fgets(line, sizeof(line), f)) {
        maps_stack |= strstr(line, "[stack]") != NULL;
    }
    if (f) fclose(f);
    CHECK(maps_stack);
    CHECK(ptrace(PTRACE_SETOPTIONS, pid, 0, (void *)(PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL)) == 0);
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &(siginfo_t){0}) == 0);
    int stops = 0, entries = 0;
    bool entry = true, rewrote = false, checked = false;
    for (;;) {
        CHECK(ptrace(PTRACE_SYSCALL, pid, 0, 0) == 0);
        CHECK(waitpid(pid, &st, 0) == pid);
        if (WIFEXITED(st)) {
            break;
        }
        CHECK(WIFSTOPPED(st) && WSTOPSIG(st) == (SIGTRAP | 0x80));
        CHECK(get_regs(pid, regs) == 0);
        stops++;
        if (entry) {
            entries++;
            if (regs[REG_NR_IDX] == SYS_getppid && !rewrote) {
                regs[REG_NR_IDX] = SYS_getpid;
                CHECK(set_regs(pid, regs) == 0);
                rewrote = true;
            }
        } else if (rewrote && regs[REG_NR_IDX] == SYS_getpid && !checked) {
            CHECK((long)regs[REG_RET_IDX] == pid); // getppid() ran as getpid()
            checked = true;
        }
        entry = !entry;
    }
    CHECK(WEXITSTATUS(st) == 7 && rewrote && stops >= 5 && stops == entries * 2 - 1); // exit_group() never returns

    // Single step through a loop
    pid = traced_child(step_body);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st));
    unsigned long last = 0;
    int steps = 0;
    for (;; steps++) {
        CHECK(ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == 0);
        CHECK(waitpid(pid, &st, 0) == pid);
        if (WIFEXITED(st)) {
            break;
        }
        CHECK(WIFSTOPPED(st) && WSTOPSIG(st) == SIGTRAP);
        CHECK(get_regs(pid, regs) == 0 && regs[REG_PC_IDX] != last);
        last = regs[REG_PC_IDX];
    }
    CHECK(WEXITSTATUS(st) == 0 && steps > 40); // The loop ran correctly, one instruction at a time

    // Exec and fork events
    pid = traced_child(exec_body);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st));
    CHECK(ptrace(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACEEXEC) == 0);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) && st >> 8 == (SIGTRAP | PTRACE_EVENT_EXEC << 8));
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 9);

    pid = traced_child(fork_body);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st));
    CHECK(ptrace(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACEFORK) == 0);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) && st >> 8 == (SIGTRAP | PTRACE_EVENT_FORK << 8));
    unsigned long grandchild = 0;
    CHECK(ptrace(PTRACE_GETEVENTMSG, pid, 0, &grandchild) == 0 && grandchild > (unsigned long)pid);
    CHECK(waitpid((pid_t)grandchild, &st, __WALL) == (pid_t)grandchild && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    CHECK(ptrace(PTRACE_CONT, (pid_t)grandchild, 0, 0) == 0);
    CHECK(waitpid((pid_t)grandchild, &st, __WALL) == (pid_t)grandchild && WIFEXITED(st) && WEXITSTATUS(st) == 3);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == 0);
    // The grandchild's exit brings SIGCHLD, which the tracer passes on.
    siginfo_t si;
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGCHLD);
    CHECK(ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_signo == SIGCHLD && si.si_code == CLD_EXITED);
    CHECK(ptrace(PTRACE_CONT, pid, 0, (void *)SIGCHLD) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 4);

    // Attaching to a running process, and detaching again
    pid = fork();
    if (pid == 0) {
        for (;;) pause();
    }
    nap(20);
    CHECK(ptrace(PTRACE_ATTACH, pid, 0, 0) == 0);
    CHECK(ptrace(PTRACE_ATTACH, pid, 0, 0) == -1 && errno == EPERM);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    CHECK(get_regs(pid, regs) == 0 && regs[REG_PC_IDX] != 0);
    CHECK(ptrace(PTRACE_DETACH, pid, 0, 0) == 0);
    CHECK(ptrace(PTRACE_CONT, pid, 0, 0) == -1 && errno == ESRCH);
    kill(pid, SIGTERM);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);

    // PTRACE_SEIZE and PTRACE_INTERRUPT
    pid = fork();
    if (pid == 0) {
        for (;;) pause();
    }
    CHECK(ptrace(PTRACE_SEIZE, pid, 0, (void *)PTRACE_O_EXITKILL) == 0);
    CHECK(ptrace(PTRACE_INTERRUPT, pid, 0, 0) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSTOPPED(st) && st >> 8 == (SIGTRAP | PTRACE_EVENT_STOP << 8));
    CHECK(ptrace(PTRACE_KILL, pid, 0, 0) == 0);
    CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    return 0;
}

// Run `dyn_test layout`, a dynamically linked program that prints where its parts are, into `out`.
static int layout_of(char *out, size_t size, bool fixed)
{
    int p[2];
    if (pipe(p) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        if (fixed) personality(ADDR_NO_RANDOMIZE);
        execl("/usr/vos/bin/dyn_test", "dyn_test", "layout", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    ssize_t n = 0, got;
    while ((got = read(p[0], out + n, size - 1 - (size_t)n)) > 0) n += got;
    out[n] = '\0';
    close(p[0]);
    int st;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 && n > 20 ? 0 : -1;
}

static int t_aslr(void)
{
    char a[160], b[160], c[160], d[160];
    CHECK(layout_of(a, sizeof(a), false) == 0 && layout_of(b, sizeof(b), false) == 0);
    unsigned long fa[5], fb[5];
    CHECK(sscanf(a, "%lx %lx %lx %lx %lx", &fa[0], &fa[1], &fa[2], &fa[3], &fa[4]) == 5);
    CHECK(sscanf(b, "%lx %lx %lx %lx %lx", &fb[0], &fb[1], &fb[2], &fb[3], &fb[4]) == 5);
    // Program, stack, heap, mmap region, and dynamic linker all move (a coincidence in one is
    // possible, in three or more it is not)
    int moved = 0;
    for (int i = 0; i < 5; i++) moved += fa[i] != fb[i];
    CHECK(moved >= 3);
    // personality(ADDR_NO_RANDOMIZE) is inherited across exec and turns it off
    CHECK(layout_of(c, sizeof(c), true) == 0 && layout_of(d, sizeof(d), true) == 0);
    CHECK(strcmp(c, d) == 0);
    CHECK(personality(0xffffffff) == 0);
    return 0;
}

static bool file_has(const char *path, const char *needle)
{
    char buf[4096];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = '\0';
    return strstr(buf, needle) != NULL;
}

// Run `fn` in a child process and return its exit status.
static int in_child(int (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0) _exit(fn());
    int st;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

static int as_user_mount(void)
{
    if (setuid(1000) != 0) return 2;
    return mount("none", "/tmp/km", "tmpfs", 0, NULL) == -1 && errno == EPERM &&
           chroot("/tmp") == -1 && errno == EPERM && mknod("/tmp/kn_user", S_IFCHR | 0600, makedev(1, 3)) == -1 &&
           errno == EPERM ? 0 : 1;
}

static int t_mount(void)
{
    mkdir("/tmp/km", 0755);
    CHECK(mount("none", "/tmp/km", "tmpfs", 0, "mode=0750") == 0);
    struct stat st;
    CHECK(stat("/tmp/km", &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0750);
    struct statfs sf;
    CHECK(statfs("/tmp/km", &sf) == 0 && sf.f_type == 0x01021994);
    CHECK(file_has("/proc/mounts", "none /tmp/km tmpfs rw 0 0"));
    int fd = open("/tmp/km/f", O_CREAT | O_RDWR, 0644);
    CHECK(fd >= 0 && write(fd, "mounted", 7) == 7);
    CHECK(umount("/tmp/km") == -1 && errno == EBUSY);
    close(fd);
    struct stat st2;
    CHECK(stat("/tmp", &st2) == 0 && stat("/tmp/km", &st) == 0 && st.st_dev != st2.st_dev);
    CHECK(rename("/tmp/km/f", "/tmp/kmf") == -1 && errno == EXDEV);
    CHECK(mount(NULL, "/tmp/km", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0);
    CHECK(file_has("/proc/mounts", "none /tmp/km tmpfs ro 0 0"));
    CHECK(umount("/tmp/km") == 0);
    CHECK(stat("/tmp/km/f", &st) == -1 && errno == ENOENT);
    CHECK(!file_has("/proc/mounts", "/tmp/km"));
    // Lazy unmount keeps open files working
    CHECK(mount("none", "/tmp/km", "tmpfs", 0, NULL) == 0);
    fd = open("/tmp/km/g", O_CREAT | O_RDWR, 0644);
    CHECK(fd >= 0 && write(fd, "lazy", 4) == 4);
    CHECK(umount2("/tmp/km", MNT_DETACH) == 0);
    char buf[8] = {0};
    CHECK(pread(fd, buf, 4, 0) == 4 && memcmp(buf, "lazy", 4) == 0);
    close(fd);
    // procfs and devfs mount again elsewhere
    mkdir("/tmp/kp", 0755);
    CHECK(mount("proc", "/tmp/kp", "proc", 0, NULL) == 0);
    CHECK(stat("/tmp/kp/self/status", &st) == 0);
    CHECK(umount("/tmp/kp") == 0);
    CHECK(mount("dev", "/tmp/kp", "devtmpfs", 0, NULL) == 0);
    fd = open("/tmp/kp/null", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1);
    close(fd);
    CHECK(umount("/tmp/kp") == 0);
    // Errors
    CHECK(mount("none", "/tmp/km", "nosuchfs", 0, NULL) == -1 && errno == ENODEV);
    CHECK(umount("/proc") == -1 && errno == EBUSY);
    CHECK(umount("/tmp/km") == -1 && errno == EINVAL);
    CHECK(in_child(as_user_mount) == 0);
    rmdir("/tmp/km");
    rmdir("/tmp/kp");
    return 0;
}

static int chrooted(void)
{
    char cwd[64];
    if (chroot("/tmp/kc") != 0 || chdir("/") != 0) return 2;
    if (access("/hello", R_OK) != 0 || access("/../../hello", R_OK) != 0) return 3;
    if (!getcwd(cwd, sizeof(cwd)) || strcmp(cwd, "/") != 0) return 4;
    if (chdir("/sub/..//sub") != 0 || !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, "/sub") != 0) return 5;
    if (access("/tmp/kc", F_OK) == 0) return 6;
    if (chdir("..") != 0 || chdir("..") != 0 || !getcwd(cwd, sizeof(cwd)) || strcmp(cwd, "/") != 0) return 7;
    // Children inherit the root
    pid_t pid = fork();
    if (pid == 0) _exit(access("/hello", R_OK) == 0 ? 0 : 1);
    int st;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : 8;
}

static int t_chroot(void)
{
    mkdir("/tmp/kc", 0755);
    mkdir("/tmp/kc/sub", 0755);
    int fd = open("/tmp/kc/hello", O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0);
    close(fd);
    int r = in_child(chrooted);
    if (r != 0) printf("  chroot child: %d\n", r);
    CHECK(r == 0);
    CHECK(access("/tmp/kc/hello", F_OK) == 0); // The parent is not affected
    unlink("/tmp/kc/hello");
    rmdir("/tmp/kc/sub");
    rmdir("/tmp/kc");
    return 0;
}

static int t_mknod(void)
{
    const char *paths[] = {"/tmp/knull", "/root/knull"}; // tmpfs and vFS
    for (int i = 0; i < 2; i++) {
        unlink(paths[i]);
        CHECK(mknod(paths[i], S_IFCHR | 0666, makedev(1, 3)) == 0);
        struct stat st;
        CHECK(stat(paths[i], &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(1, 3));
        int fd = open(paths[i], O_RDWR);
        char c;
        CHECK(fd >= 0 && write(fd, "abc", 3) == 3 && read(fd, &c, 1) == 0);
        close(fd);
        CHECK(unlink(paths[i]) == 0);
    }
    unlink("/tmp/kzero");
    CHECK(mknod("/tmp/kzero", S_IFCHR | 0600, makedev(1, 5)) == 0);
    int fd = open("/tmp/kzero", O_RDONLY);
    char z[4] = {1, 1, 1, 1};
    CHECK(fd >= 0 && read(fd, z, 4) == 4 && z[0] == 0 && z[3] == 0);
    close(fd);
    unlink("/tmp/kzero");
    unlink("/tmp/kblk");
    CHECK(mknod("/tmp/kblk", S_IFBLK | 0600, makedev(8, 0)) == 0);
    struct stat st;
    CHECK(stat("/tmp/kblk", &st) == 0 && S_ISBLK(st.st_mode));
    CHECK(open("/tmp/kblk", O_RDONLY) == -1 && errno == ENXIO);
    unlink("/tmp/kblk");
    CHECK(mknod("/tmp/kbad", S_IFDIR | 0600, 0) == -1 && errno == EINVAL);
    return 0;
}

// Read the queued inotify events into `masks` and `names`; returns how many.
static int read_events(int fd, uint32_t *masks, uint32_t *cookies, char names[][16], int max)
{
    char buf[1024] __attribute__((aligned(8)));
    ssize_t n = read(fd, buf, sizeof(buf));
    int count = 0;
    for (ssize_t at = 0; n > 0 && at < n && count < max; count++) {
        struct inotify_event *e = (struct inotify_event *)(void *)(buf + at);
        masks[count] = e->mask;
        cookies[count] = e->cookie;
        snprintf(names[count], 16, "%s", e->len ? e->name : "");
        at += (ssize_t)(sizeof(*e) + e->len);
    }
    return count;
}

static int t_inotify(void)
{
    mkdir("/tmp/ki", 0755);
    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(in >= 0);
    char buf[64];
    CHECK(read(in, buf, sizeof(buf)) == -1 && errno == EAGAIN);
    int dw = inotify_add_watch(in, "/tmp/ki", IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO);
    CHECK(dw > 0);
    int fd = open("/tmp/ki/a", O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0);
    int fw = inotify_add_watch(in, "/tmp/ki/a", IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF);
    CHECK(fw > 0 && fw != dw);
    CHECK(write(fd, "x", 1) == 1 && write(fd, "y", 1) == 1); // Merged into one event
    close(fd);
    CHECK(chmod("/tmp/ki/a", 0600) == 0);
    CHECK(rename("/tmp/ki/a", "/tmp/ki/b") == 0);
    CHECK(mkdir("/tmp/ki/d", 0755) == 0);
    CHECK(rmdir("/tmp/ki/d") == 0);
    CHECK(unlink("/tmp/ki/b") == 0);
    struct pollfd p = {.fd = in, .events = POLLIN};
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
    int ioq = 0;
    CHECK(ioctl(in, FIONREAD, &ioq) == 0 && ioq > 0);
    uint32_t m[16], c[16];
    char names[16][16];
    int n = read_events(in, m, c, names, 16);
    const uint32_t want[] = {IN_CREATE, IN_MODIFY, IN_CLOSE_WRITE, IN_ATTRIB, IN_MOVED_FROM, IN_MOVED_TO,
                             IN_CREATE | IN_ISDIR, IN_DELETE | IN_ISDIR, IN_DELETE, IN_DELETE_SELF, IN_IGNORED};
    const char *want_names[] = {"a", "", "", "", "a", "b", "d", "d", "b", "", ""};
    if (n != 11) {
        for (int i = 0; i < n; i++) printf("  event %d: %x %s\n", i, m[i], names[i]);
    }
    CHECK(n == 11);
    for (int i = 0; i < n; i++) {
        CHECK(m[i] == want[i] && strcmp(names[i], want_names[i]) == 0);
    }
    CHECK(c[4] != 0 && c[4] == c[5]); // The two halves of the rename share a cookie
    CHECK(inotify_rm_watch(in, dw) == 0);
    n = read_events(in, m, c, names, 16);
    CHECK(n == 1 && m[0] == IN_IGNORED);
    CHECK(inotify_rm_watch(in, dw) == -1 && errno == EINVAL);
    close(in);
    rmdir("/tmp/ki");
    return 0;
}

static int t_splice(void)
{
    int fd = open("/tmp/ksp", O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK(fd >= 0 && write(fd, "hello world", 11) == 11);
    int p[2];
    CHECK(pipe(p) == 0);
    loff_t off = 6;
    CHECK(splice(fd, &off, p[1], NULL, 5, 0) == 5 && off == 11);
    char buf[16] = {0};
    CHECK(read(p[0], buf, sizeof(buf)) == 5 && memcmp(buf, "world", 5) == 0);
    CHECK(write(p[1], "ABC", 3) == 3);
    off = 0;
    CHECK(splice(p[0], NULL, fd, &off, 3, 0) == 3 && off == 3);
    CHECK(pread(fd, buf, 11, 0) == 11 && memcmp(buf, "ABClo world", 11) == 0);
    CHECK(splice(fd, NULL, fd, NULL, 3, 0) == -1 && errno == EINVAL);
    CHECK(splice(p[0], &off, fd, NULL, 3, 0) == -1 && errno == ESPIPE);
    int out = open("/tmp/ksp2", O_CREAT | O_TRUNC | O_RDWR, 0644);
    loff_t in_off = 3, out_off = 0;
    CHECK(out >= 0 && copy_file_range(fd, &in_off, out, &out_off, 100, 0) == 8 && in_off == 11 && out_off == 8);
    CHECK(pread(out, buf, 16, 0) == 8 && memcmp(buf, "lo world", 8) == 0);
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && copy_file_range(fd, NULL, out, NULL, 3, 0) == 3);
    CHECK(lseek(fd, 0, SEEK_CUR) == 3 && pread(out, buf, 3, 0) == 3 && memcmp(buf, "ABC", 3) == 0);
    in_off = 0;
    out_off = 2;
    CHECK(copy_file_range(fd, &in_off, fd, &out_off, 4, 0) == -1 && errno == EINVAL);
    close(out);
    close(fd);
    close(p[0]);
    close(p[1]);
    unlink("/tmp/ksp");
    unlink("/tmp/ksp2");
    return 0;
}

static int on_cpu(void)
{
    unsigned cpu = 99;
    return syscall(SYS_getcpu, &cpu, NULL, NULL) == 0 ? (int)cpu : -1;
}

static int t_affinity(void)
{
    cpu_set_t all, one;
    CHECK(sched_getaffinity(0, sizeof(all), &all) == 0 && CPU_ISSET(0, &all));
    int n = CPU_COUNT(&all);
    for (int cpu = 0; cpu < n && cpu < 2; cpu++) {
        CPU_ZERO(&one);
        CPU_SET(cpu, &one);
        CHECK(sched_setaffinity(0, sizeof(one), &one) == 0);
        for (int i = 0; i < 20; i++) {
            CHECK(on_cpu() == cpu);
            sched_yield();
        }
        cpu_set_t got;
        CHECK(sched_getaffinity(0, sizeof(got), &got) == 0 && CPU_COUNT(&got) == 1 && CPU_ISSET(cpu, &got));
    }
    CPU_ZERO(&one);
    CHECK(sched_setaffinity(0, sizeof(one), &one) == -1 && errno == EINVAL);
    CHECK(sched_setaffinity(0, sizeof(all), &all) == 0);
    CHECK(sched_getaffinity(0, sizeof(one), &one) == 0 && CPU_EQUAL(&one, &all));
    CHECK(sched_getaffinity(999999, sizeof(one), &one) == -1 && errno == ESRCH);
    return 0;
}

static int user_rt(void)
{
    if (setuid(1000) != 0) return 2;
    struct sched_param sp = {.sched_priority = 5};
    if (syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp) != -1 || errno != EPERM) return 1;
    sp.sched_priority = 0;
    return syscall(SYS_sched_setscheduler, 0, SCHED_BATCH, &sp) == 0 ? 0 : 3;
}

static int t_sched(void)
{
    struct sched_param sp = {.sched_priority = 10};
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER);
    CHECK(syscall(SYS_sched_get_priority_max, SCHED_FIFO) == 99 && syscall(SYS_sched_get_priority_min, SCHED_RR) == 1);
    CHECK(syscall(SYS_sched_get_priority_max, SCHED_OTHER) == 0);
    CHECK(syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp) == 0);
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_FIFO);
    sp.sched_priority = 0;
    CHECK(syscall(SYS_sched_getparam, 0, &sp) == 0 && sp.sched_priority == 10);
    // A child inherits the policy
    pid_t pid = fork();
    if (pid == 0) _exit(syscall(SYS_sched_getscheduler, 0) == SCHED_FIFO ? 0 : 1);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    sp.sched_priority = 20;
    CHECK(syscall(SYS_sched_setscheduler, 0, SCHED_RR, &sp) == 0 && syscall(SYS_sched_getscheduler, 0) == SCHED_RR);
    struct timespec q;
    CHECK(syscall(SYS_sched_rr_get_interval, 0, &q) == 0 && (q.tv_sec > 0 || q.tv_nsec > 0));
    sp.sched_priority = 0;
    CHECK(syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_sched_setscheduler, 0, 42, &sp) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &sp) == 0 && syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER);
    CHECK(in_child(user_rt) == 0);
    return 0;
}

static int touch_pages(void)
{
    // Space touches past the 16-page anonymous fault-around window so each triggers a fault.
    size_t sz = 64 * 16 * 4096;
    char *m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m != MAP_FAILED) {
        madvise(m, sz, MADV_NOHUGEPAGE);
        for (int i = 0; i < 64; i++) m[i * 16 * 4096] = 1;
    }
    return 0;
}

static int t_rusage(void)
{
    struct rusage a, b;
    CHECK(getrusage(RUSAGE_SELF, &a) == 0 && a.ru_maxrss > 0);
    touch_pages();
    nap(20);
    CHECK(getrusage(RUSAGE_SELF, &b) == 0);
    CHECK(b.ru_minflt >= a.ru_minflt + 64 && b.ru_maxrss >= a.ru_maxrss && b.ru_nvcsw > a.ru_nvcsw);
    CHECK(getrusage(RUSAGE_THREAD, &b) == 0 && b.ru_nvcsw > 0);
    CHECK(getrusage(RUSAGE_CHILDREN, &a) == 0);
    CHECK(in_child(touch_pages) == 0);
    CHECK(getrusage(RUSAGE_CHILDREN, &b) == 0 && b.ru_minflt >= a.ru_minflt + 64 && b.ru_maxrss >= 256);
    CHECK(getrusage(42, &b) == -1 && errno == EINVAL);
    return 0;
}

static int t_shm(void)
{
    int id = shmget(IPC_PRIVATE, 8192, IPC_CREAT | 0600);
    CHECK(id >= 0);
    char *p = shmat(id, NULL, 0);
    CHECK(p != (void *)-1);
    strcpy(p, "parent");
    struct shmid_ds ds;
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_segsz == 8192 && ds.shm_nattch == 1 && ds.shm_cpid == getpid());
    pid_t pid = fork();
    if (pid == 0) {
        struct shmid_ds c;
        if (shmctl(id, IPC_STAT, &c) != 0 || c.shm_nattch != 2) _exit(1);
        strcpy(p + 4096, "inherited");
        char *q = shmat(id, NULL, SHM_RDONLY);
        if (q == (void *)-1 || strcmp(q, "parent") != 0) _exit(2);
        _exit(0);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(strcmp(p + 4096, "inherited") == 0);
    CHECK(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_nattch == 1);
    // A keyed segment is found again, and IPC_EXCL refuses a second creation
    key_t key = 0x5eed;
    int k = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(k >= 0 && shmget(key, 4096, 0) == k);
    CHECK(shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST);
    CHECK(shmget(key, 1 << 20, 0) == -1 && errno == EINVAL);
    CHECK(shmctl(k, IPC_RMID, NULL) == 0 && shmget(key, 4096, 0) == -1 && errno == ENOENT);
    // Removal waits for the last detach
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    CHECK(strcmp(p, "parent") == 0 && shmctl(id, IPC_STAT, &ds) == 0 && (ds.shm_perm.mode & 01000));
    CHECK(shmdt(p) == 0 && shmctl(id, IPC_STAT, &ds) == -1 && errno == EINVAL);
    CHECK(shmdt(p) == -1 && errno == EINVAL);
    struct shm_info info;
    CHECK(shmctl(0, SHM_INFO, (struct shmid_ds *)&info) >= 0);
    return 0;
}

struct kmsg { long type; char text[32]; };

static int t_msg(void)
{
    int q = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    CHECK(q >= 0);
    struct kmsg m = {1, "one"};
    CHECK(msgsnd(q, &m, 4, 0) == 0);
    m = (struct kmsg){3, "three"};
    CHECK(msgsnd(q, &m, 6, 0) == 0);
    m = (struct kmsg){2, "two"};
    CHECK(msgsnd(q, &m, 4, 0) == 0);
    struct msqid_ds ds;
    CHECK(msgctl(q, IPC_STAT, &ds) == 0 && ds.msg_qnum == 3 && ds.msg_cbytes == 14 && ds.msg_lspid == getpid());
    CHECK(msgrcv(q, &m, sizeof(m.text), 2, 0) == 4 && m.type == 2 && strcmp(m.text, "two") == 0);
    CHECK(msgrcv(q, &m, 2, 3, 0) == -1 && errno == E2BIG);
    CHECK(msgrcv(q, &m, 2, 3, MSG_NOERROR) == 2 && m.type == 3 && memcmp(m.text, "th", 2) == 0);
    CHECK(msgrcv(q, &m, sizeof(m.text), -5, 0) == 4 && m.type == 1);
    CHECK(msgrcv(q, &m, sizeof(m.text), 0, IPC_NOWAIT) == -1 && errno == ENOMSG);
    pid_t pid = fork();
    if (pid == 0) {
        struct kmsg r;
        if (msgrcv(q, &r, sizeof(r.text), 7, 0) != 5 || strcmp(r.text, "late") != 0) _exit(1);
        _exit(msgrcv(q, &r, sizeof(r.text), 0, 0) == -1 && errno == EIDRM ? 0 : 2);
    }
    nap(50);
    m = (struct kmsg){7, "late"};
    CHECK(msgsnd(q, &m, 5, 0) == 0);
    nap(50);
    CHECK(msgctl(q, IPC_RMID, NULL) == 0);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(msgsnd(q, &m, 5, 0) == -1 && errno == EINVAL);
    return 0;
}

static int t_sem(void)
{
    int s = semget(IPC_PRIVATE, 2, IPC_CREAT | 0600);
    CHECK(s >= 0);
    CHECK(semctl(s, 0, SETVAL, 1) == 0 && semctl(s, 1, SETVAL, 2) == 0);
    unsigned short vals[2];
    CHECK(semctl(s, 0, GETALL, vals) == 0 && vals[0] == 1 && vals[1] == 2);
    struct sembuf down = {0, -1, 0}, nowait = {0, -1, IPC_NOWAIT};
    CHECK(semop(s, &down, 1) == 0 && semctl(s, 0, GETVAL) == 0);
    CHECK(semop(s, &nowait, 1) == -1 && errno == EAGAIN);
    struct sembuf zero = {1, 0, 0};
    struct timespec ts = {0, 50 * 1000000};
    CHECK(semtimedop(s, &zero, 1, &ts) == -1 && errno == EAGAIN);
    // Several operations happen together or not at all
    struct sembuf both[2] = {{1, -2, IPC_NOWAIT}, {0, -1, IPC_NOWAIT}};
    CHECK(semop(s, both, 2) == -1 && errno == EAGAIN && semctl(s, 1, GETVAL) == 2);
    // A child blocks until the parent posts; SEM_UNDO puts its take back at exit
    pid_t pid = fork();
    if (pid == 0) {
        struct sembuf take = {0, -1, SEM_UNDO};
        _exit(semop(s, &take, 1) == 0 && semctl(s, 0, GETVAL) == 0 ? 0 : 1);
    }
    nap(50);
    CHECK(semctl(s, 0, GETNCNT) == 1);
    struct sembuf up = {0, 1, 0};
    CHECK(semop(s, &up, 1) == 0);
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(semctl(s, 0, GETVAL) == 1 && semctl(s, 0, GETPID) > 0);
    struct semid_ds ds;
    CHECK(semctl(s, 0, IPC_STAT, &ds) == 0 && ds.sem_nsems == 2);
    CHECK(semctl(s, 0, SETVAL, 40000) == -1 && errno == ERANGE);
    CHECK(semctl(s, 0, IPC_RMID) == 0 && semop(s, &up, 1) == -1 && errno == EINVAL);
    return 0;
}

static volatile sig_atomic_t mq_signals;
static void mq_count(int sig) { (void)sig; mq_signals++; }

static int t_mqueue(void)
{
    mq_unlink("/kmq");
    struct mq_attr attr = {.mq_maxmsg = 4, .mq_msgsize = 64};
    mqd_t q = mq_open("/kmq", O_CREAT | O_EXCL | O_RDWR, 0600, &attr);
    CHECK(q != (mqd_t)-1);
    CHECK(mq_open("/kmq", O_CREAT | O_EXCL | O_RDWR, 0600, &attr) == (mqd_t)-1 && errno == EEXIST);
    CHECK(mq_send(q, "low", 4, 1) == 0 && mq_send(q, "high", 5, 5) == 0 && mq_send(q, "low2", 5, 1) == 0);
    char buf[64];
    unsigned prio;
    CHECK(mq_receive(q, buf, 10, &prio) == -1 && errno == EMSGSIZE);
    CHECK(mq_receive(q, buf, sizeof(buf), &prio) == 5 && prio == 5 && strcmp(buf, "high") == 0);
    CHECK(mq_receive(q, buf, sizeof(buf), &prio) == 4 && strcmp(buf, "low") == 0);
    struct mq_attr got;
    CHECK(mq_getattr(q, &got) == 0 && got.mq_maxmsg == 4 && got.mq_msgsize == 64 && got.mq_curmsgs == 1);
    CHECK(mq_receive(q, buf, sizeof(buf), &prio) == 5 && strcmp(buf, "low2") == 0);
    struct mq_attr nb = {.mq_flags = O_NONBLOCK};
    CHECK(mq_setattr(q, &nb, NULL) == 0);
    CHECK(mq_receive(q, buf, sizeof(buf), NULL) == -1 && errno == EAGAIN);
    nb.mq_flags = 0;
    CHECK(mq_setattr(q, &nb, NULL) == 0);
    struct timespec past;
    clock_gettime(CLOCK_REALTIME, &past);
    CHECK(mq_timedreceive(q, buf, sizeof(buf), NULL, &past) == -1 && errno == ETIMEDOUT);
    // A message arriving in the empty queue raises the registered signal once
    on_signal(SIGUSR2, mq_count, SA_RESTART);
    struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR2};
    CHECK(mq_notify(q, &ev) == 0 && mq_notify(q, &ev) == -1 && errno == EBUSY);
    pid_t pid = fork();
    if (pid == 0) {
        mqd_t w = mq_open("/kmq", O_WRONLY);
        _exit(w != (mqd_t)-1 && mq_send(w, "ping", 5, 0) == 0 ? 0 : 1);
    }
    int st;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    for (int i = 0; i < 50 && !mq_signals; i++) nap(5);
    CHECK(mq_signals == 1);
    // Full queue: a nonblocking send fails, and poll sees readability
    for (int i = 0; i < 3; i++) CHECK(mq_send(q, "x", 1, 0) == 0);
    struct pollfd pf = {.fd = q, .events = POLLIN | POLLOUT};
    CHECK(poll(&pf, 1, 0) == 1 && pf.revents == POLLIN);
    CHECK(mq_timedsend(q, "y", 1, 0, &past) == -1 && errno == ETIMEDOUT);
    CHECK(mq_unlink("/kmq") == 0 && mq_open("/kmq", O_RDWR) == (mqd_t)-1 && errno == ENOENT);
    CHECK(mq_receive(q, buf, sizeof(buf), NULL) == 5 && strcmp(buf, "ping") == 0); // Still usable
    CHECK(mq_close(q) == 0);
    on_signal(SIGUSR2, SIG_DFL, 0);
    return 0;
}

static void *race_reader(void *arg)
{
    int fd = *(int *)arg;
    char buf[64];
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0 && errno != EAGAIN && errno != EBADF && errno != ENOTCONN && errno != ECONNRESET) {
            break;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        poll(&pfd, 1, 0);
    }
    return NULL;
}

static void *backlog_connector(void *arg)
{
    uint16_t port = *(uint16_t *)arg;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return (void *)(uintptr_t)1;
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(port);
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    close(fd);
    return (void *)(uintptr_t)(rc != 0);
}

static int t_net_backlog(void)
{
    // listen() backlog > 8 and loopback connect() waits instead of ECONNREFUSED when full
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    socklen_t sl = sizeof(sa);
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &sl) == 0);
    CHECK(listen(lfd, 64) == 0);

    int fds[32];
    for (int i = 0; i < 32; i++) {
        fds[i] = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(fds[i] >= 0);
        CHECK(connect(fds[i], (struct sockaddr *)&sa, sizeof(sa)) == 0);
    }
    for (int i = 0; i < 32; i++) {
        int c = accept(lfd, NULL, NULL);
        CHECK(c >= 0);
        close(c);
        close(fds[i]);
    }
    close(lfd);

    // Small backlog (2): 3rd concurrent connect waits until accept() frees a slot
    int l2 = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(l2 >= 0);
    sa.sin_port = 0;
    CHECK(bind(l2, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    sl = sizeof(sa);
    CHECK(getsockname(l2, (struct sockaddr *)&sa, &sl) == 0);
    CHECK(listen(l2, 2) == 0);
    uint16_t port = ntohs(sa.sin_port);
    pthread_t th[6];
    for (int i = 0; i < 6; i++) {
        CHECK(pthread_create(&th[i], NULL, backlog_connector, &port) == 0);
    }
    for (int i = 0; i < 6; i++) {
        int c = accept(l2, NULL, NULL);
        CHECK(c >= 0);
        close(c);
    }
    for (int i = 0; i < 6; i++) {
        void *res = NULL;
        pthread_join(th[i], &res);
        CHECK(res == NULL);
    }
    close(l2);

    // UDP receive queue holds > 16 datagrams (byte-bounded by SO_RCVBUF)
    int us = socket(AF_INET, SOCK_DGRAM, 0);
    int uc = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(us >= 0 && uc >= 0);
    sa.sin_port = 0;
    CHECK(bind(us, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    sl = sizeof(sa);
    CHECK(getsockname(us, (struct sockaddr *)&sa, &sl) == 0);
    char msg[64] = "udp-burst";
    for (int i = 0; i < 40; i++) {
        CHECK(sendto(uc, msg, sizeof(msg), 0, (struct sockaddr *)&sa, sizeof(sa)) == (ssize_t)sizeof(msg));
    }
    int got = 0;
    for (int i = 0; i < 40; i++) {
        char rx[64];
        if (recv(us, rx, sizeof(rx), MSG_DONTWAIT) == (ssize_t)sizeof(msg)) got++;
    }
    CHECK(got == 40);
    close(us);
    close(uc);
    return 0;
}

static int t_sock_race(void)
{
    // Concurrent recv/poll + close on AF_UNIX and AF_INET TCP sockets (checked under KASAN)
    for (int iter = 0; iter < 16; iter++) {
        int pair[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        pthread_t r1, r2;
        CHECK(pthread_create(&r1, NULL, race_reader, &pair[0]) == 0);
        CHECK(pthread_create(&r2, NULL, race_reader, &pair[1]) == 0);
        close(pair[0]);
        close(pair[1]);
        pthread_join(r1, NULL);
        pthread_join(r2, NULL);
    }
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    socklen_t sl = sizeof(sa);
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &sl) == 0);
    CHECK(listen(lfd, 16) == 0);
    for (int iter = 0; iter < 16; iter++) {
        int cfd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(cfd >= 0);
        CHECK(connect(cfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        int sfd = accept(lfd, NULL, NULL);
        CHECK(sfd >= 0);
        pthread_t r;
        CHECK(pthread_create(&r, NULL, race_reader, &sfd) == 0);
        shutdown(sfd, SHUT_RDWR);
        close(sfd);
        close(cfd);
        pthread_join(r, NULL);
    }
    close(lfd);
    return 0;
}

static long raw_clone_stack0_and_exit(unsigned long flags)
{
#if defined(__riscv)
    register long a0 __asm__("a0") = (long)flags;
    register long a1 __asm__("a1") = 0;
    register long a2 __asm__("a2") = 0;
    register long a3 __asm__("a3") = 0;
    register long a4 __asm__("a4") = 0;
    register long a7 __asm__("a7") = SYS_clone;
    __asm__ __volatile__(
        "ecall\n"
        "bnez a0, 1f\n"
        "li a0, 0\n"
        "li a7, %6\n"
        "ecall\n"
        "1:\n"
        : "+r"(a0), "+r"(a7)
        : "r"(a1), "r"(a2), "r"(a3), "r"(a4), "i"(SYS_exit)
        : "memory");
    return a0;
#elif defined(__aarch64__)
    register long x0 __asm__("x0") = (long)flags;
    register long x1 __asm__("x1") = 0;
    register long x2 __asm__("x2") = 0;
    register long x3 __asm__("x3") = 0;
    register long x4 __asm__("x4") = 0;
    register long x8 __asm__("x8") = SYS_clone;
    __asm__ __volatile__(
        "svc #0\n"
        "cbnz x0, 1f\n"
        "mov x0, #0\n"
        "mov x8, %6\n"
        "svc #0\n"
        "1:\n"
        : "+r"(x0), "+r"(x8)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "i"(SYS_exit)
        : "memory");
    return x0;
#else
    (void)flags;
    return -ENOSYS;
#endif
}

static int t_clone_args(void)
{
    errno = 0;
    CHECK(syscall(SYS_clone, CLONE_SIGHAND, 0, 0, 0, 0) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(syscall(SYS_clone, CLONE_VM | CLONE_THREAD, 0, 0, 0, 0) == -1 && errno == EINVAL);
    // CLONE_THREAD with stack == 0 must succeed and keep the current stack pointer
    long tid = raw_clone_stack0_and_exit(CLONE_VM | CLONE_SIGHAND | CLONE_THREAD | CLONE_FILES);
    CHECK(tid > 0);
    nap(20);
    return 0;
}

// A listener bound to 127.0.0.1 (as telnetd is) takes connections to 127.0.0.1 only: not through
// the guest's own address, nor from the network (the smoke tests check that from the host).
static int t_bindaddr(void)
{
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(19170)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(srv, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(srv, 4) == 0);
    struct sockaddr_in own = a;
    own.sin_addr.s_addr = inet_addr("10.0.2.15");
    int c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&own, sizeof(own)) < 0 && errno == ECONNREFUSED);
    close(c);
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof(a)) == 0);
    int s = accept(srv, NULL, NULL);
    CHECK(s >= 0);
    close(s);
    close(c);
    close(srv);
    // A listener on every address still takes both
    srv = socket(AF_INET, SOCK_STREAM, 0);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    CHECK(bind(srv, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(srv, 4) == 0);
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&own, sizeof(own)) == 0);
    s = accept(srv, NULL, NULL);
    CHECK(s >= 0);
    close(s);
    close(c);
    close(srv);
    return 0;
}

static const struct { const char *name; int (*fn)(void); } tests[] = {
    {"mask", t_mask}, {"fpu", t_fpu}, {"fault", t_fault}, {"status", t_status},
    {"interrupt", t_interrupt}, {"pipe", t_pipe}, {"jobs", t_jobs}, {"threads", t_threads},
    {"spawn", t_spawn}, {"tcp", t_tcp}, {"time", t_time}, {"protect", t_protect},
    {"membarrier", t_membarrier}, {"capacity", t_capacity}, {"epoll", t_epoll}, {"tcpnet", t_tcpnet},
    {"ptrace", t_ptrace}, {"aslr", t_aslr}, {"mount", t_mount}, {"chroot", t_chroot}, {"mknod", t_mknod},
    {"inotify", t_inotify}, {"splice", t_splice}, {"affinity", t_affinity}, {"sched", t_sched},
    {"rusage", t_rusage}, {"shm", t_shm}, {"msg", t_msg}, {"sem", t_sem}, {"mqueue", t_mqueue},
    {"netbacklog", t_net_backlog}, {"sockrace", t_sock_race}, {"cloneargs", t_clone_args},
    {"bindaddr", t_bindaddr},
};

// For job-control checks: wait a minute, and say "foreground" once the process, continued
// after a stop, owns the terminal. A test then sends ^C only after the shell has handed the
// terminal over: bash names the job first, and `fg` sends no SIGCONT to a job `bg` resumed.
static volatile sig_atomic_t continued;
static void on_cont(int sig) { (void)sig; continued = 1; }

static int hold(void)
{
    on_signal(SIGCONT, on_cont, 0);
    puts("holding");
    for (int i = 0; i < 1200; i++) {
        nap(50);
        if (continued && tcgetpgrp(STDIN_FILENO) == getpgrp()) {
            continued = 0;
            puts("foreground");
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "exit9") == 0) return 9;
    if (argc > 1 && strcmp(argv[1], "ipcobjs") == 0) { // Keyed objects for ipcs and ipcrm to find
        return shmget(0x1234, 4096, IPC_CREAT | 0640) < 0 || msgget(0x1235, IPC_CREAT | 0600) < 0 ||
               semget(0x1236, 3, IPC_CREAT | 0600) < 0;
    }
    if (argc > 1 && strcmp(argv[1], "spin") == 0) { puts("spinning"); for (;;) {} }
    if (argc > 1 && strcmp(argv[1], "hold") == 0) return hold();
    int failed = 0, ran = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        double t0 = now();
        int bad = tests[i].fn();
        printf("  %-10s %s (%.2fs)\n", tests[i].name, bad ? "FAIL" : "ok", now() - t0);
        failed += bad;
        ran++;
    }
    printf("[TEST] kernel_test: %s (%d/%d)\n", failed ? "FAIL" : "PASS", ran - failed, ran);
    return failed != 0;
}
