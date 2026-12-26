// FILE: user/apps/uring_test.c
// io_uring checks (Phase 24 step 7): Linux's ABI through raw system calls, for the operations
// vOS supports, including requests that wait (a pipe read, an accept, a poll, a timeout), a
// full completion queue, and errors. Ends with a batched-read measurement.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SYS_setup 425
#define SYS_enter 426
#define SYS_register 427

enum { OP_NOP = 0, OP_READV = 1, OP_WRITEV = 2, OP_FSYNC = 3, OP_POLL_ADD = 6, OP_TIMEOUT = 11,
       OP_ACCEPT = 13, OP_OPENAT = 18, OP_CLOSE = 19, OP_READ = 22, OP_WRITE = 23, OP_SEND = 26,
       OP_RECV = 27 };

struct sqe {
    uint8_t opcode, flags;
    uint16_t ioprio;
    int32_t fd;
    uint64_t off, addr;
    uint32_t len, op_flags;
    uint64_t user_data;
    uint16_t buf_index, personality;
    int32_t file_index;
    uint64_t addr3, pad;
};
struct cqe {
    uint64_t user_data;
    int32_t res;
    uint32_t flags;
};
struct params {
    uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle, features, wq_fd, resv[3];
    uint32_t sq_head, sq_tail, sq_mask, sq_ring_entries, sq_flags, sq_dropped, sq_array, sq_resv;
    uint64_t sq_user;
    uint32_t cq_head, cq_tail, cq_mask, cq_ring_entries, cq_overflow, cq_cqes, cq_flags, cq_resv;
    uint64_t cq_user;
};

struct ring {
    int fd;
    struct params p;
    uint8_t *mem;
    struct sqe *sqes;
    unsigned *sq_head, *sq_tail, *sq_array, *sq_flags, *cq_head, *cq_tail;
    struct cqe *cqes;
};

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

static int ring_init(struct ring *r, unsigned entries, unsigned flags, unsigned cq)
{
    memset(r, 0, sizeof(*r));
    r->p.flags = flags;
    r->p.cq_entries = cq;
    r->fd = (int)syscall(SYS_setup, entries, &r->p);
    if (r->fd < 0) {
        return -1;
    }
    size_t ring_len = r->p.sq_array + r->p.sq_entries * sizeof(unsigned);
    size_t cq_len = r->p.cq_cqes + r->p.cq_entries * sizeof(struct cqe);
    ring_len = ring_len > cq_len ? ring_len : cq_len;
    r->mem = mmap(NULL, ring_len, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0);
    r->sqes = mmap(NULL, r->p.sq_entries * sizeof(struct sqe), PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0x10000000);
    if (r->mem == MAP_FAILED || r->sqes == MAP_FAILED) {
        return -1;
    }
    r->sq_head = (unsigned *)(r->mem + r->p.sq_head);
    r->sq_tail = (unsigned *)(r->mem + r->p.sq_tail);
    r->sq_array = (unsigned *)(r->mem + r->p.sq_array);
    r->sq_flags = (unsigned *)(r->mem + r->p.sq_flags);
    r->cq_head = (unsigned *)(r->mem + r->p.cq_head);
    r->cq_tail = (unsigned *)(r->mem + r->p.cq_tail);
    r->cqes = (struct cqe *)(r->mem + r->p.cq_cqes);
    return 0;
}

static struct sqe *get_sqe(struct ring *r)
{
    unsigned tail = *r->sq_tail;
    if (tail - __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE) >= r->p.sq_entries) {
        return NULL;
    }
    unsigned i = tail & (r->p.sq_entries - 1);
    struct sqe *s = &r->sqes[i];
    memset(s, 0, sizeof(*s));
    r->sq_array[i] = i;
    __atomic_store_n(r->sq_tail, tail + 1, __ATOMIC_RELEASE);
    return s;
}

static struct sqe *prep(struct ring *r, uint8_t op, int fd, uint64_t addr, uint32_t len, uint64_t off, uint64_t data)
{
    struct sqe *s = get_sqe(r);
    if (s) {
        s->opcode = op, s->fd = fd, s->addr = addr, s->len = len, s->off = off, s->user_data = data;
    }
    return s;
}

static int enter(struct ring *r, unsigned submit, unsigned wait)
{
    return (int)syscall(SYS_enter, r->fd, submit, wait, wait ? 1U : 0U, NULL, 0);
}

// Take the next completion, if any.
static int reap(struct ring *r, struct cqe *out)
{
    unsigned head = *r->cq_head;
    if (head == __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    *out = r->cqes[head & (r->p.cq_entries - 1)];
    __atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
    return 1;
}

static int wait_one(struct ring *r, struct cqe *out)
{
    while (!reap(r, out)) {
        unsigned queued = *r->sq_tail - __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
        if (enter(r, queued, 1) < 0 && errno != EINTR) {
            return 0;
        }
    }
    return 1;
}

static void ring_free(struct ring *r)
{
    munmap(r->mem, 4096);
    munmap(r->sqes, r->p.sq_entries * sizeof(struct sqe));
    close(r->fd);
}

static void test_basics(void)
{
    struct ring r;
    struct cqe c;
    struct params bad = {.flags = 1U << 1}; // SQPOLL
    CHECK(syscall(SYS_setup, 8, &bad) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_setup, 0, &bad) == -1 && errno == EINVAL);
    CHECK(ring_init(&r, 6, 0, 0) == 0);
    CHECK(r.p.sq_entries == 8 && r.p.cq_entries == 16 && (r.p.features & 1));
    CHECK((fcntl(r.fd, F_GETFD) & FD_CLOEXEC) != 0);

    prep(&r, OP_NOP, -1, 0, 0, 0, 0xabcdef);
    CHECK(enter(&r, 1, 1) == 1 && reap(&r, &c) == 1 && c.user_data == 0xabcdef && c.res == 0);
    prep(&r, 200, -1, 0, 0, 0, 7); // No such operation
    prep(&r, OP_READ, 999, 0, 0, 0, 8);
    CHECK(enter(&r, 2, 2) == 2);
    CHECK(reap(&r, &c) == 1 && c.user_data == 7 && c.res == -EINVAL);
    CHECK(reap(&r, &c) == 1 && c.user_data == 8 && c.res == -EBADF);
    struct sqe *s = prep(&r, OP_NOP, -1, 0, 0, 0, 9);
    s->flags = 1; // A fixed file: not supported
    CHECK(enter(&r, 1, 1) == 1 && reap(&r, &c) == 1 && c.res == -EINVAL);
    CHECK(syscall(SYS_register, r.fd, 0, NULL, 0) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_enter, 0, 0, 0, 0, NULL, 0) == -1 && errno == EOPNOTSUPP);

    // Files: open, read at an offset and at the position, vectored, fsync, close.
    const char *path = "/tmp/uring.txt";
    int tf = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(tf >= 0 && write(tf, "hello, ring", 11) == 11);
    close(tf);
    prep(&r, OP_OPENAT, AT_FDCWD, (uint64_t)(uintptr_t)path, 0, 0, 1)->op_flags = O_RDWR;
    CHECK(enter(&r, 1, 1) == 1 && reap(&r, &c) == 1 && c.res >= 0);
    int fd = c.res;
    char buf[32] = {0};
    prep(&r, OP_READ, fd, (uint64_t)(uintptr_t)buf, 5, 7, 2);
    CHECK(enter(&r, 1, 1) == 1 && reap(&r, &c) == 1 && c.res == 4 && memcmp(buf, "ring", 4) == 0);
    char a[6] = {0}, b[6] = {0};
    struct iovec iov[2] = {{a, 5}, {b, 6}};
    prep(&r, OP_READV, fd, (uint64_t)(uintptr_t)iov, 2, 0, 3);
    CHECK(enter(&r, 1, 1) == 1 && reap(&r, &c) == 1 && c.res == 11 && memcmp(a, "hello", 5) == 0 &&
          memcmp(b, ", ring", 6) == 0);
    prep(&r, OP_WRITE, fd, (uint64_t)(uintptr_t)"!", 1, (uint64_t)-1, 4); // At the position: 0
    prep(&r, OP_FSYNC, fd, 0, 0, 0, 5);
    prep(&r, OP_CLOSE, fd, 0, 0, 0, 6);
    CHECK(enter(&r, 3, 3) == 3);
    int got = 0;
    while (reap(&r, &c)) {
        CHECK(c.res == (c.user_data == 4 ? 1 : 0));
        got++;
    }
    CHECK(got == 3 && fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    tf = open(path, O_RDONLY);
    CHECK(tf >= 0 && read(tf, buf, sizeof(buf)) == 11 && buf[0] == '!');
    close(tf);
    ring_free(&r);
}

static volatile int signals;

static void on_signal(int sig)
{
    (void)sig;
    signals++;
}

static void test_waiting(void)
{
    struct ring r;
    struct cqe c;
    CHECK(ring_init(&r, 8, 0, 0) == 0);
    int pfd[2];
    CHECK(pipe(pfd) == 0);

    // A read of an empty pipe waits; another process's write completes it.
    char buf[16] = {0};
    prep(&r, OP_READ, pfd[0], (uint64_t)(uintptr_t)buf, sizeof(buf), (uint64_t)-1, 10);
    CHECK(enter(&r, 1, 0) == 1 && !reap(&r, &c));
    pid_t pid = fork();
    if (pid == 0) {
        usleep(100000);
        _exit(write(pfd[1], "piped", 5) == 5 ? 0 : 1);
    }
    double t0 = now();
    CHECK(wait_one(&r, &c) && c.user_data == 10 && c.res == 5 && memcmp(buf, "piped", 5) == 0);
    CHECK(now() - t0 > 0.05);
    waitpid(pid, NULL, 0);

    // poll_add, then a write and a timeout that waits for one completion.
    prep(&r, OP_POLL_ADD, pfd[0], 0, 0, 0, 11)->op_flags = POLLIN;
    CHECK(enter(&r, 1, 0) == 1 && !reap(&r, &c));
    CHECK(write(pfd[1], "x", 1) == 1);
    CHECK(wait_one(&r, &c) && c.user_data == 11 && (c.res & POLLIN));
    CHECK(read(pfd[0], buf, sizeof(buf)) == 1);
    struct { int64_t sec, nsec; } ts = {0, 80000000};
    prep(&r, OP_TIMEOUT, -1, (uint64_t)(uintptr_t)&ts, 1, 0, 12);
    t0 = now();
    CHECK(wait_one(&r, &c) && c.user_data == 12 && c.res == -ETIME && now() - t0 > 0.07);
    ts.sec = 5;
    prep(&r, OP_TIMEOUT, -1, (uint64_t)(uintptr_t)&ts, 1, 1, 13); // Or after one completion
    prep(&r, OP_NOP, -1, 0, 0, 0, 14);
    CHECK(enter(&r, 2, 2) == 2);
    int seen = 0;
    while (reap(&r, &c)) {
        seen |= c.user_data == 14 && c.res == 0 ? 1 : c.user_data == 13 && c.res == 0 ? 2 : 4;
    }
    CHECK(seen == 3);

    // send and recv on a socket pair; accept on a listening socket.
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    prep(&r, OP_RECV, sv[1], (uint64_t)(uintptr_t)buf, sizeof(buf), 0, 15);
    CHECK(enter(&r, 1, 0) == 1 && !reap(&r, &c));
    prep(&r, OP_SEND, sv[0], (uint64_t)(uintptr_t)"sock", 4, 0, 16);
    CHECK(enter(&r, 1, 2) == 1);
    seen = 0;
    while (reap(&r, &c)) {
        seen |= c.user_data == 16 && c.res == 4 ? 1 : c.user_data == 15 && c.res == 4 ? 2 : 4;
    }
    CHECK(seen == 3 && memcmp(buf, "sock", 4) == 0);
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    strcpy(sa.sun_path, "/tmp/uring.sock");
    unlink(sa.sun_path);
    CHECK(ls >= 0 && bind(ls, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(ls, 4) == 0);
    prep(&r, OP_ACCEPT, ls, 0, 0, 0, 17);
    CHECK(enter(&r, 1, 0) == 1 && !reap(&r, &c));
    pid = fork();
    if (pid == 0) {
        int cs = socket(AF_UNIX, SOCK_STREAM, 0);
        usleep(50000);
        _exit(connect(cs, (struct sockaddr *)&sa, sizeof(sa)) == 0 ? 0 : 1);
    }
    CHECK(wait_one(&r, &c) && c.user_data == 17 && c.res >= 0);
    waitpid(pid, NULL, 0);
    close(c.res);
    close(ls), close(sv[0]), close(sv[1]);

    // A full completion queue keeps completions (NODROP) and says so in the SQ flags.
    struct ring small;
    CHECK(ring_init(&small, 4, 0, 0) == 0 && small.p.cq_entries == 8);
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 4; i++) {
            prep(&small, OP_NOP, -1, 0, 0, 0, (uint64_t)(round * 4 + i));
        }
        CHECK(enter(&small, 4, 0) == 4);
    }
    CHECK(*small.sq_flags & 2);
    int n = 0;
    for (;;) {
        if (!reap(&small, &c)) {
            if (enter(&small, 0, 0) < 0 || !reap(&small, &c)) {
                break;
            }
        }
        CHECK(c.user_data == (uint64_t)n);
        n++;
    }
    CHECK(n == 12 && !(*small.sq_flags & 2));
    ring_free(&small);

    // A signal ends a wait: with requests submitted, the count is returned; else EINTR.
    struct sigaction act = {.sa_handler = on_signal}; // No SA_RESTART
    sigaction(SIGUSR1, &act, NULL);
    prep(&r, OP_READ, pfd[0], (uint64_t)(uintptr_t)buf, 1, (uint64_t)-1, 18);
    for (int round = 0; round < 2; round++) {
        pid = fork();
        if (pid == 0) {
            usleep(50000);
            kill(getppid(), SIGUSR1);
            _exit(0);
        }
        long n2 = syscall(SYS_enter, r.fd, round == 0 ? 1U : 0U, 1, 1U, NULL, 0);
        CHECK(round == 0 ? n2 == 1 : n2 == -1 && errno == EINTR);
        waitpid(pid, NULL, 0);
    }
    CHECK(signals == 2 && !reap(&r, &c));
    close(pfd[0]), close(pfd[1]);
    ring_free(&r);
}

// Reading /dev/zero 64 bytes at a time: one system call per read, or 32 reads per io_uring_enter().
static void measure(void)
{
    enum { READS = 2048, BATCH = 32 };
    static char buf[BATCH][64];
    int z = open("/dev/zero", O_RDONLY);
    double t0 = now();
    for (int i = 0; i < READS; i++) {
        CHECK(read(z, buf[0], 64) == 64);
    }
    double direct = (now() - t0) / READS * 1e6;
    struct ring r;
    struct cqe c;
    CHECK(ring_init(&r, BATCH, 0, 0) == 0);
    t0 = now();
    for (int i = 0; i < READS / BATCH; i++) {
        for (int k = 0; k < BATCH; k++) {
            prep(&r, OP_READ, z, (uint64_t)(uintptr_t)buf[k], 64, (uint64_t)-1, (uint64_t)k);
        }
        CHECK(enter(&r, BATCH, BATCH) == BATCH);
        for (int k = 0; k < BATCH; k++) {
            CHECK(reap(&r, &c) && c.res == 64);
        }
    }
    double ring = (now() - t0) / READS * 1e6;
    printf("io_uring: %.2f us per 64-byte read through read(), %.2f us batched %d per enter\n", direct, ring, BATCH);
    t0 = now();
    for (int i = 0; i < READS; i++) {
        (void)getppid();
    }
    double sys = (now() - t0) / READS * 1e6;
    t0 = now();
    for (int i = 0; i < READS / BATCH; i++) {
        for (int k = 0; k < BATCH; k++) {
            prep(&r, OP_NOP, -1, 0, 0, 0, (uint64_t)k);
        }
        CHECK(enter(&r, BATCH, BATCH) == BATCH);
        for (int k = 0; k < BATCH; k++) {
            CHECK(reap(&r, &c) && c.res == 0);
        }
    }
    double nop = (now() - t0) / READS * 1e6;
    printf("io_uring: %.2f us per getppid(), %.2f us per nop batched %d per enter\n", sys, nop, BATCH);
    ring_free(&r);
    close(z);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    test_basics();
    test_waiting();
    measure();
    printf("[TEST] uring_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
