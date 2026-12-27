// FILE: user/apps/qos_test.c
// Per-thread QoS checks (Phase 27 decision 2, docs/qos.md): bands share a hart by their
// weights, nice divides a band's share and never carries a thread past another band, real-time
// throttling still leaves ordinary threads time, and the interface (qos_set/qos_get,
// per-thread setpriority, sched_setattr, /proc) behaves as documented. Runs as root.
//
// Shares are measured with spinning threads pinned to hart 0, each counting loop turns; the
// main thread waits on another hart. Arguments pick checks (see main); `quick` is the interface.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "vos_qos.h"

static int failures;

#define CHECK(cond, ...)                        \
    do {                                        \
        if (!(cond)) {                          \
            printf("FAIL line %d: ", __LINE__); \
            printf(__VA_ARGS__);                \
            printf("\n");                       \
            failures++;                         \
        }                                       \
    } while (0)

static int gettid_(void)
{
    return (int)syscall(SYS_gettid);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
    struct timespec ts = {(time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL)};
    nanosleep(&ts, NULL);
}

static void pin(int hart)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(hart, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

// ===== Spinning workers =====

struct worker {
    int qos;      // Class to run in (-1: leave it)
    int nice;     // Nice value to run at
    int fifo;     // SCHED_FIFO priority (0: ordinary)
    int idle;     // SCHED_IDLE
    int tid;
    pthread_t thread;
    volatile int ready;
    volatile uint64_t count;
};

static volatile int stop_flag;
static volatile int go_flag;

static void *spin(void *arg)
{
    struct worker *w = arg;
    w->tid = gettid_();
    pin(0);
    if (w->nice != 0) {
        setpriority(PRIO_PROCESS, 0, w->nice); // This thread only
    }
    if (w->fifo) {
        struct sched_param sp = {.sched_priority = w->fifo};
        // musl's sched_setscheduler() is a stub (ENOSYS): the system call itself
        if (syscall(SYS_sched_setscheduler, 0, SCHED_FIFO, &sp) != 0) {
            printf("FAIL: sched_setscheduler(SCHED_FIFO): errno %d\n", errno);
            failures++;
        }
    }
    if (w->idle) {
        struct sched_param sp = {.sched_priority = 0};
        if (syscall(SYS_sched_setscheduler, 0, 5 /* SCHED_IDLE */, &sp) != 0) {
            printf("FAIL: sched_setscheduler(SCHED_IDLE): errno %d\n", errno);
            failures++;
        }
    }
    w->ready = 1;
    while (!go_flag) {
    }
    // The class is set while the thread already spins, so that a band change of a running or
    // waiting thread is exercised too (main does it once all have started)
    uint64_t n = 0;
    while (!stop_flag) {
        n++;
        if ((n & 0xffff) == 0) {
            w->count = n;
        }
    }
    w->count = n;
    return NULL;
}

// Run `n` workers on hart 0 for `ms` milliseconds; their counts are left in `w`.
static void run_workers(struct worker *w, int n, unsigned ms)
{
    stop_flag = 0;
    go_flag = 0;
    for (int i = 0; i < n; i++) {
        w[i].ready = 0;
        w[i].count = 0;
        pthread_create(&w[i].thread, NULL, spin, &w[i]);
    }
    for (int i = 0; i < n; i++) {
        while (!w[i].ready) {
            sleep_ns(1000000);
        }
    }
    go_flag = 1;
    sleep_ns(50000000); // All spin in the default band for a moment
    for (int i = 0; i < n; i++) {
        if (w[i].qos >= 0) {
            CHECK(qos_set(w[i].tid, w[i].qos) == 0, "qos_set(%d, %d): errno %d", w[i].tid, w[i].qos, errno);
        }
    }
    uint64_t start[8];
    for (int i = 0; i < n; i++) {
        start[i] = w[i].count;
    }
    sleep_ns((uint64_t)ms * 1000000ULL);
    uint64_t end[8];
    for (int i = 0; i < n; i++) {
        end[i] = w[i].count;
    }
    stop_flag = 1;
    for (int i = 0; i < n; i++) {
        pthread_join(w[i].thread, NULL);
        w[i].count = end[i] - start[i];
    }
}

static double share_ratio(const struct worker *a, const struct worker *b)
{
    return b->count ? (double)a->count / (double)b->count : 1e9;
}

// Two classes on one hart: the share follows the band weights, whatever the nice values.
static void test_pair(const char *what, int qa, int na, int qb, int nb, double expect, double lo, double hi)
{
    struct worker w[2] = {{.qos = qa, .nice = na}, {.qos = qb, .nice = nb}};
    run_workers(w, 2, 1200);
    double r = share_ratio(&w[0], &w[1]);
    printf("  %s: %s/nice %d vs %s/nice %d = %.2f to 1 (weights give %.2f)\n", what,
           qos_class_name(qa), na, qos_class_name(qb), nb, r, expect);
    CHECK(r > lo && r < hi, "%s: ratio %.2f outside %.2f..%.2f", what, r, lo, hi);
}

// ===== Tests =====

// Bands share a hart by their weights: default 1024, utility 256, user-initiated 3072.
static void test_bands(void)
{
    test_pair("band share", QOS_DEFAULT, 0, QOS_UTILITY, 0, 4.0, 2.5, 6.5);
    test_pair("band share", QOS_USER_INITIATED, 0, QOS_DEFAULT, 0, 3.0, 2.0, 4.5);
    test_pair("band share", QOS_USER_INTERACTIVE, 0, QOS_BACKGROUND, 0, 256.0, 40.0, 1e12);
    // Unspecified threads run in the default band: no difference between the two
    test_pair("unspecified is default", QOS_UNSPECIFIED, 0, QOS_DEFAULT, 0, 1.0, 0.7, 1.43);
}

// nice cannot cross a band: utility at nice -20 still loses to default at nice 19 by the band
// weights (flat EEVDF weights would give utility 5900 to 1).
static void test_no_crossing(void)
{
    test_pair("no crossing", QOS_DEFAULT, 19, QOS_UTILITY, -20, 4.0, 2.5, 6.5);
    test_pair("no crossing", QOS_USER_INTERACTIVE, 19, QOS_USER_INITIATED, -20, 2.67, 1.7, 4.0);
}

// Within a band nice works as on Linux: nice 0 vs nice 5 is 1024 to 335.
static void test_nice_in_band(void)
{
    test_pair("nice in band", QOS_UNSPECIFIED, 0, QOS_UNSPECIFIED, 5, 3.06, 2.0, 4.5);
    test_pair("nice in band", QOS_UTILITY, 0, QOS_UTILITY, 5, 3.06, 2.0, 4.5);
    test_pair("nice in band", QOS_USER_INTERACTIVE, 0, QOS_USER_INTERACTIVE, 5, 3.06, 2.0, 4.5);
}

// Real-time throttling still applies: a SCHED_FIFO spinner leaves a background thread on the
// same hart about 5% (50 ms of each second), and with two ordinary bands waiting, they split it.
static void test_rt_cap(void)
{
    struct worker w[3] = {{.qos = -1, .fifo = 10}, {.qos = QOS_BACKGROUND}, {.qos = QOS_DEFAULT}};
    run_workers(w, 2, 2000);
    double frac = (double)w[1].count / (double)(w[0].count + w[1].count);
    printf("  rt cap: background thread beside SCHED_FIFO gets %.1f%% (throttling leaves 5%%)\n", frac * 100);
    CHECK(frac > 0.02 && frac < 0.12, "background share beside FIFO %.3f", frac);
    run_workers(w, 3, 2000);
    double fair = (double)(w[1].count + w[2].count) / (double)(w[0].count + w[1].count + w[2].count);
    double split = share_ratio(&w[2], &w[1]);
    printf("  rt cap: ordinary threads beside SCHED_FIFO get %.1f%%, default vs background %.1f to 1\n",
           fair * 100, split);
    CHECK(fair > 0.02 && fair < 0.12, "ordinary share beside FIFO %.3f", fair);
    // The bands still order what is left (32 to 1 by weight, but 100 ms in 10 ms ticks is coarse)
    CHECK(split > 3.0, "default vs background beside FIFO %.2f", split);
}

// A user-interactive thread that sleeps 4 ms at a time among default-band hogs on its hart
// runs again soon after it wakes: its band's deadline comes before theirs.
static double lat_avg_us, lat_max_us;

static void *lat_sleeper(void *arg)
{
    (void)arg;
    pin(0);
    qos_set(0, QOS_USER_INTERACTIVE);
    uint64_t total = 0, worst = 0;
    int rounds = 200;
    for (int i = 0; i < rounds; i++) {
        uint64_t t0 = now_ns();
        sleep_ns(4000000);
        uint64_t late = now_ns() - t0 - 4000000;
        total += late;
        worst = late > worst ? late : worst;
        for (volatile int k = 0; k < 2000; k++) {
        }
    }
    lat_avg_us = (double)total / rounds / 1000.0;
    lat_max_us = (double)worst / 1000.0;
    return NULL;
}

static void test_latency(void)
{
    struct worker w[2] = {{.qos = QOS_DEFAULT}, {.qos = QOS_DEFAULT}};
    stop_flag = 0;
    go_flag = 1;
    for (int i = 0; i < 2; i++) {
        w[i].ready = 0;
        pthread_create(&w[i].thread, NULL, spin, &w[i]);
    }
    for (int i = 0; i < 2; i++) {
        while (!w[i].ready) {
            sleep_ns(1000000);
        }
    }
    pthread_t t;
    pthread_create(&t, NULL, lat_sleeper, NULL);
    pthread_join(t, NULL);
    stop_flag = 1;
    for (int i = 0; i < 2; i++) {
        pthread_join(w[i].thread, NULL);
    }
    printf("  wake-up among 2 default hogs, user-interactive: avg %.0f us late, max %.0f us\n",
           lat_avg_us, lat_max_us);
    CHECK(lat_avg_us < 3000, "user-interactive wake-up avg %.0f us", lat_avg_us);
}

// ===== Interface =====

static bool status_has(int tid, const char *needle)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

struct parked {
    int tid;
    volatile int ready, done;
    int qos_seen, nice_seen;
};

static void *park(void *arg)
{
    struct parked *p = arg;
    p->tid = gettid_();
    p->qos_seen = qos_get(0, QOS_GET_REQUESTED); // Inherited from the creating thread
    errno = 0;
    p->nice_seen = getpriority(PRIO_PROCESS, 0);
    p->ready = 1;
    while (!p->done) {
        sleep_ns(2000000);
    }
    return NULL;
}

struct sched_attr_abi {
    uint32_t size, sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime, sched_deadline, sched_period;
    uint32_t sched_util_min, sched_util_max;
};

static void test_interface(void)
{
    int me = gettid_();
    // A thread that never set a class is unspecified and runs in the default band
    CHECK(qos_get(0, QOS_GET_REQUESTED) == QOS_UNSPECIFIED, "initial requested %d", qos_get(0, QOS_GET_REQUESTED));
    CHECK(qos_get(0, QOS_GET_EFFECTIVE) == QOS_DEFAULT, "initial effective %d", qos_get(0, QOS_GET_EFFECTIVE));
    CHECK(status_has(me, "Qos:\tdefault") && status_has(me, "QosRequested:\tunspecified"), "/proc status initial");
    CHECK(qos_set(0, 6) == -1 && errno == EINVAL, "qos_set(6) errno %d", errno);
    CHECK(qos_get(0, 2) == -1 && errno == EINVAL, "qos_get(which 2) errno %d", errno);
    CHECK(qos_set(999999, QOS_UTILITY) == -1 && errno == ESRCH, "qos_set(no such tid) errno %d", errno);

    // Threads inherit the class and nice value of the thread that creates them
    CHECK(qos_set(0, QOS_UTILITY) == 0, "qos_set(utility)");
    setpriority(PRIO_PROCESS, 0, 3);
    struct parked a = {0};
    pthread_t ta;
    pthread_create(&ta, NULL, park, &a);
    while (!a.ready) {
        sleep_ns(1000000);
    }
    CHECK(a.qos_seen == QOS_UTILITY, "new thread class %d", a.qos_seen);
    CHECK(a.nice_seen == 3, "new thread nice %d", a.nice_seen);
    CHECK(status_has(a.tid, "Qos:\tutility") && status_has(a.tid, "Nice:\t3"), "/proc task status of new thread");

    // nice belongs to the thread: changing one thread's leaves the other's alone
    CHECK(setpriority(PRIO_PROCESS, (id_t)a.tid, 7) == 0, "setpriority(tid)");
    errno = 0;
    CHECK(getpriority(PRIO_PROCESS, (id_t)a.tid) == 7, "getpriority(tid) %d", getpriority(PRIO_PROCESS, (id_t)a.tid));
    errno = 0;
    CHECK(getpriority(PRIO_PROCESS, 0) == 3, "caller nice changed to %d", getpriority(PRIO_PROCESS, 0));
    // The class too
    CHECK(qos_set(a.tid, QOS_BACKGROUND) == 0, "qos_set(tid)");
    CHECK(qos_get(a.tid, QOS_GET_EFFECTIVE) == QOS_BACKGROUND, "other thread class");
    CHECK(qos_get(0, QOS_GET_REQUESTED) == QOS_UTILITY, "caller class changed");

    // sched_setattr()/sched_getattr() read and write the thread's nice value
    struct sched_attr_abi attr = {.size = sizeof(attr), .sched_policy = SCHED_OTHER, .sched_nice = 11};
    CHECK(syscall(SYS_sched_setattr, a.tid, &attr, 0) == 0, "sched_setattr errno %d", errno);
    memset(&attr, 0, sizeof(attr));
    CHECK(syscall(SYS_sched_getattr, a.tid, &attr, sizeof(attr), 0) == 0, "sched_getattr errno %d", errno);
    CHECK(attr.sched_nice == 11 && attr.sched_policy == SCHED_OTHER && attr.size == 56, "getattr nice %d policy %u size %u",
          attr.sched_nice, attr.sched_policy, attr.size);
    struct sched_attr_abi keep = {.size = 48, .sched_flags = 0x10 /* KEEP_PARAMS */, .sched_nice = -5};
    CHECK(syscall(SYS_sched_setattr, a.tid, &keep, 0) == 0, "sched_setattr KEEP_PARAMS errno %d", errno);
    errno = 0;
    CHECK(getpriority(PRIO_PROCESS, (id_t)a.tid) == 11, "KEEP_PARAMS changed nice");
    struct sched_attr_abi dl = {.size = sizeof(dl), .sched_policy = 6 /* SCHED_DEADLINE */};
    CHECK(syscall(SYS_sched_setattr, a.tid, &dl, 0) == -1 && errno == EINVAL, "SCHED_DEADLINE errno %d", errno);
    struct sched_attr_abi small = {.size = 20};
    CHECK(syscall(SYS_sched_setattr, a.tid, &small, 0) == -1 && errno == E2BIG && small.size == 56, "small attr");

    // A child process inherits the forking thread's class and nice value, and an unprivileged
    // process may not change a root thread's class
    pid_t pid = fork();
    if (pid == 0) {
        int ok = qos_get(0, QOS_GET_REQUESTED) == QOS_UTILITY && getpriority(PRIO_PROCESS, 0) == 3;
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            _exit(3);
        }
        int denied = qos_set(a.tid, QOS_USER_INTERACTIVE) == -1 && errno == EPERM;
        int own = qos_set(0, QOS_USER_INTERACTIVE) == 0; // Any class for its own threads
        _exit(ok ? (denied ? (own ? 0 : 4) : 2) : 1);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child checks: exit %d", WEXITSTATUS(st));

    a.done = 1;
    pthread_join(ta, NULL);
    qos_set(0, QOS_UNSPECIFIED);
    setpriority(PRIO_PROCESS, 0, 0);
    CHECK(qos_get(0, QOS_GET_REQUESTED) == QOS_UNSPECIFIED, "reset to unspecified");
    printf("  interface: qos_set/qos_get, inheritance, per-thread nice, sched_setattr, /proc checked\n");
}

#define FUTEX_LOCK_PI 6
#define FUTEX_UNLOCK_PI 7
#define FUTEX_TID_MASK 0x3fffffffU

// SCHED_IDLE weighs 3, as on Linux: a nice-0 thread gets about 340 times its time, and even a
// nice-19 one (weight 15) about 5 times
static void test_idle(void)
{
    struct worker a[2] = {{.qos = -1}, {.qos = -1, .idle = 1}};
    run_workers(a, 2, 1200);
    double r = share_ratio(&a[0], &a[1]);
    printf("  idle: nice 0 vs SCHED_IDLE = %.1f to 1 (weights give 341)\n", r);
    CHECK(r > 60.0, "SCHED_IDLE ratio %.1f", r);
    struct worker b[2] = {{.qos = -1, .nice = 19}, {.qos = -1, .idle = 1}};
    run_workers(b, 2, 1200);
    r = share_ratio(&b[0], &b[1]);
    printf("  idle: nice 19 vs SCHED_IDLE = %.1f to 1 (weights give 5)\n", r);
    CHECK(r > 2.5 && r < 12.0, "SCHED_IDLE vs nice 19 ratio %.1f", r);
}

// Disk I/O of the background class waits while other I/O is going on (docs/qos.md)
static volatile int io_stop;

static uint64_t blk_stat(const char *key)
{
    FILE *f = fopen("/proc/vos/blk", "r");
    char line[128];
    uint64_t v = 0;
    size_t n = strlen(key);
    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, n) == 0 && line[n] == '=') {
            v = strtoull(line + n + 1, NULL, 10);
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

static void write_sync(const char *path)
{
    static char block[16384];
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        if (write(fd, block, sizeof(block)) < 0) {
            printf("  io: write failed: errno %d\n", errno);
        }
        fsync(fd);
        close(fd);
    }
}

static void *io_writer(void *arg)
{
    int *rounds = arg;
    pin(0); // Its own hart: the background thread is held back by I/O, not by the CPU bands
    while (!io_stop) {
        write_sync("/root/.qos_io_fg");
        (*rounds)++;
    }
    return NULL;
}

static void test_io(void)
{
    uint64_t before = blk_stat("throttled");
    int fg_rounds = 0;
    io_stop = 0;
    pthread_t t;
    pthread_create(&t, NULL, io_writer, &fg_rounds);
    qos_set(0, QOS_BACKGROUND);
    int bg_rounds = 0;
    for (uint64_t t0 = now_ns(); now_ns() - t0 < 1500000000ULL; bg_rounds++) {
        write_sync("/root/.qos_io_bg");
    }
    qos_set(0, QOS_UNSPECIFIED);
    io_stop = 1;
    pthread_join(t, NULL);
    uint64_t throttled = blk_stat("throttled") - before;
    unlink("/root/.qos_io_fg");
    unlink("/root/.qos_io_bg");
    printf("  io: background %d writes, default %d, %llu throttled waits\n", bg_rounds, fg_rounds,
           (unsigned long long)throttled);
    CHECK(throttled > 0, "no throttled waits");
    CHECK(fg_rounds > bg_rounds, "background %d writes outpaced default %d", bg_rounds, fg_rounds);
}

// A thread waiting for a PI futex lends the owner its class until the owner unlocks it
static volatile uint32_t pi_word;
static volatile int pi_waiting, pi_got;

static void *pi_waiter(void *arg)
{
    (void)arg;
    pin(0);
    qos_set(0, QOS_USER_INTERACTIVE);
    pi_waiting = 1;
    long r = syscall(SYS_futex, &pi_word, FUTEX_LOCK_PI, 0, NULL, NULL, 0);
    pi_got = r == 0 && (pi_word & FUTEX_TID_MASK) == (uint32_t)gettid_();
    syscall(SYS_futex, &pi_word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
    return NULL;
}

static void test_pi_qos(void)
{
    qos_set(0, QOS_BACKGROUND);
    pi_word = (uint32_t)gettid_(); // Taken, the way user space takes an uncontended PI lock
    pi_waiting = pi_got = 0;
    pthread_t t;
    pthread_create(&t, NULL, pi_waiter, NULL);
    bool lent = false;
    for (uint64_t t0 = now_ns(); now_ns() - t0 < 2000000000ULL;) {
        if (pi_waiting && qos_get(0, QOS_GET_EFFECTIVE) == QOS_USER_INTERACTIVE) {
            lent = true;
            break;
        }
        sleep_ns(1000000);
    }
    CHECK(lent, "owner effective %d while a user-interactive thread waits", qos_get(0, QOS_GET_EFFECTIVE));
    CHECK(syscall(SYS_futex, &pi_word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0) == 0, "unlock_pi errno %d", errno);
    CHECK(qos_get(0, QOS_GET_EFFECTIVE) == QOS_BACKGROUND, "owner effective %d after unlocking",
          qos_get(0, QOS_GET_EFFECTIVE));
    pthread_join(t, NULL);
    CHECK(pi_got, "waiter did not get the lock");
    qos_set(0, QOS_UNSPECIFIED);
    printf("  pi: a PI futex owner runs at its waiter's class until it unlocks\n");
}

// A thread spinning on sched_yield() alone on its hart no longer starves the other harts of
// proc_lock: a thread on another hart still sleeps and wakes promptly
static volatile int yield_stop;

static void *yielder(void *arg)
{
    (void)arg;
    pin(0);
    while (!yield_stop) {
        sched_yield();
    }
    return NULL;
}

static void test_yield(void)
{
    yield_stop = 0;
    pthread_t t;
    pthread_create(&t, NULL, yielder, NULL);
    sleep_ns(20000000);
    uint64_t worst = 0;
    for (int i = 0; i < 100; i++) {
        uint64_t t0 = now_ns();
        sleep_ns(1000000);
        uint64_t d = now_ns() - t0;
        worst = d > worst ? d : worst;
    }
    yield_stop = 1;
    pthread_join(t, NULL);
    CHECK(worst < 200000000ULL, "1 ms sleep took up to %llu us beside a yielding thread",
          (unsigned long long)(worst / 1000));
    printf("  yield: worst 1 ms sleep beside a sched_yield() loop %llu us\n", (unsigned long long)(worst / 1000));
}

// With no argument, all checks; else the named ones: interface, pi, yield, bands, crossing, nice,
// rt, latency
static bool wanted(int argc, char **argv, const char *name)
{
    if (argc < 2) {
        return true;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], name) == 0) {
            return true;
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    pin(1); // Out of the way of the workers on hart 0
    if (wanted(argc, argv, "interface") || wanted(argc, argv, "quick")) {
        test_interface();
    }
    if (wanted(argc, argv, "idle")) {
        test_idle();
    }
    if (wanted(argc, argv, "io")) {
        test_io();
    }
    if (wanted(argc, argv, "pi") || wanted(argc, argv, "quick")) {
        test_pi_qos();
    }
    if (wanted(argc, argv, "yield") || wanted(argc, argv, "quick")) {
        test_yield();
    }
    if (wanted(argc, argv, "bands")) {
        test_bands();
    }
    if (wanted(argc, argv, "crossing")) {
        test_no_crossing();
    }
    if (wanted(argc, argv, "nice")) {
        test_nice_in_band();
    }
    if (wanted(argc, argv, "rt")) {
        test_rt_cap();
    }
    if (wanted(argc, argv, "latency")) {
        test_latency();
    }
    printf("[TEST] qos_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
