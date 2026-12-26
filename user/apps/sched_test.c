// FILE: user/apps/sched_test.c
// Scheduler checks (Phase 24 step 4, EEVDF): nice levels share a hart in proportion to their
// weights, and a thread that sleeps briefly among CPU hogs runs again soon after it wakes.
// Also measures (step 7) an epoll_wait() round trip with many idle descriptors in the set.

#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            printf("FAIL line %d: ", __LINE__);  \
            printf(__VA_ARGS__);                 \
            printf("\n");                        \
            failures++;                          \
        }                                        \
    } while (0)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void pin(int hart)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(hart, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

// A child that spins forever, on `hart` (-1: any) at `nice`
static pid_t hog(int hart, int nice)
{
    pid_t pid = fork();
    if (pid == 0) {
        if (hart >= 0) {
            pin(hart);
        }
        if (nice != 0) {
            setpriority(PRIO_PROCESS, 0, nice);
        }
        for (volatile uint64_t n = 0;; n++) {
        }
    }
    return pid;
}

// Stop a child and return the CPU time it used, in microseconds
static uint64_t reap(pid_t pid, uint64_t *children_before)
{
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    struct rusage ru;
    getrusage(RUSAGE_CHILDREN, &ru);
    uint64_t total = (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000ULL +
                     (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
    uint64_t used = total - *children_before;
    *children_before = total;
    return used;
}

static void sleep_ns(uint64_t ns)
{
    struct timespec ts = {(time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL)};
    nanosleep(&ts, NULL);
}

// Two hogs on hart 0, at nice 0 and nice 5: weights 1024 and 335, a share of about 3 to 1.
static void test_nice(void)
{
    uint64_t base = 0;
    struct rusage ru;
    getrusage(RUSAGE_CHILDREN, &ru);
    base = (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000ULL +
           (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
    pid_t a = hog(0, 0);
    pid_t b = hog(0, 5);
    sleep_ns(1500000000ULL);
    uint64_t ta = reap(a, &base);
    uint64_t tb = reap(b, &base);
    double ratio = tb ? (double)ta / (double)tb : 0;
    printf("  nice 0 vs nice 5 on one hart: %llu ms vs %llu ms (%.2f to 1; weights give 3.06)\n",
           (unsigned long long)(ta / 1000), (unsigned long long)(tb / 1000), ratio);
    CHECK(ratio > 2.0 && ratio < 4.5, "nice share %.2f", ratio);
}

// Two hogs per hart, and a thread that sleeps 4 ms at a time: how late does it run again?
static void test_latency(void)
{
    long harts = sysconf(_SC_NPROCESSORS_ONLN);
    harts = harts < 1 ? 1 : harts;
    pid_t hogs[16];
    int n = (int)(harts * 2 > 16 ? 16 : harts * 2);
    for (int i = 0; i < n; i++) {
        hogs[i] = hog(-1, 0);
    }
    sleep_ns(100000000ULL); // Let them spread over the harts
    enum { ROUNDS = 150 };
    uint64_t late[ROUNDS];
    uint64_t sum = 0;
    for (int i = 0; i < ROUNDS; i++) {
        uint64_t start = now_ns();
        sleep_ns(4000000ULL);
        late[i] = now_ns() - start - 4000000ULL;
        sum += late[i];
    }
    uint64_t base = 0;
    for (int i = 0; i < n; i++) {
        reap(hogs[i], &base);
    }
    uint64_t worst = 0;
    int over_tick = 0;
    for (int i = 0; i < ROUNDS; i++) {
        worst = late[i] > worst ? late[i] : worst;
        over_tick += late[i] > 10000000ULL;
    }
    printf("  4 ms sleeps among %d hogs on %ld harts: %llu us late on average, %llu us at worst, %d past a tick\n",
           n, harts, (unsigned long long)(sum / ROUNDS / 1000), (unsigned long long)(worst / 1000), over_tick);
    // Before EEVDF a woken thread waited behind the hogs for the next tick or more
    CHECK(sum / ROUNDS < 3000000ULL, "average wake-up delay %llu us", (unsigned long long)(sum / ROUNDS / 1000));
    CHECK(over_tick <= ROUNDS / 10, "%d sleeps woke more than a tick late", over_tick);
}

// Ping-pong with a child through two pipes while `idle` other pipes sit in the epoll set: with
// ready lists the round trip should not grow with the idle ones.
static double epoll_round_trip_us(int idle)
{
    enum { TRIPS = 1000 };
    int ep = epoll_create1(0), to_child[2], to_parent[2];
    CHECK(ep >= 0 && pipe(to_child) == 0 && pipe(to_parent) == 0, "epoll setup");
    int (*fds)[2] = calloc((size_t)idle + 1, sizeof(*fds));
    struct epoll_event ev = {.events = EPOLLIN};
    for (int i = 0; i < idle; i++) {
        CHECK(pipe(fds[i]) == 0, "idle pipe %d", i);
        ev.data.u32 = (uint32_t)i + 1;
        epoll_ctl(ep, EPOLL_CTL_ADD, fds[i][0], &ev);
    }
    ev.data.u32 = 0;
    epoll_ctl(ep, EPOLL_CTL_ADD, to_parent[0], &ev);
    pid_t pid = fork();
    if (pid == 0) {
        char c;
        close(to_child[1]); // Or it never reads end-of-file
        close(to_parent[0]);
        while (read(to_child[0], &c, 1) == 1 && write(to_parent[1], &c, 1) == 1) {
        }
        _exit(0);
    }
    uint64_t t0 = now_ns();
    for (int i = 0; i < TRIPS; i++) {
        char c = 'p';
        struct epoll_event out[4];
        CHECK(write(to_child[1], &c, 1) == 1, "ping");
        int n;
        do n = epoll_wait(ep, out, 4, -1); while (n < 0);
        CHECK(n == 1 && out[0].data.u32 == 0, "only the answering pipe is ready");
        CHECK(read(to_parent[0], &c, 1) == 1, "pong");
    }
    double us = (double)(now_ns() - t0) / TRIPS / 1000.0;
    close(to_child[1]);
    waitpid(pid, NULL, 0);
    for (int i = 0; i < idle; i++) {
        close(fds[i][0]);
        close(fds[i][1]);
    }
    free(fds);
    close(to_child[0]), close(to_parent[0]), close(to_parent[1]), close(ep);
    return us;
}

static void test_epoll(int idle)
{
    double none = epoll_round_trip_us(0), many = epoll_round_trip_us(idle);
    printf("epoll round trip: %.1f us alone, %.1f us with %d idle pipes in the set\n", none, many, idle);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    bool only_latency = argc > 1 && argv[1][0] == 'l';
    if (argc > 1 && argv[1][0] == 'e') {
        test_epoll(argc > 2 ? atoi(argv[2]) : 400);
        return failures ? 1 : 0;
    }
    if (!only_latency) {
        test_nice();
        test_epoll(400);
    }
    test_latency();
    printf("[TEST] sched_test: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
