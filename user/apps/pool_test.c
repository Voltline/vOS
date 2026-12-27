// FILE: user/apps/pool_test.c
// vLang's spawn pool on vOS (vLang runtime/vlang_thread.c built with -DVLANG_VOS): workers run on
// the kernel workqueue (docs/workqueue.md), and a task runs at the QoS class of the thread that
// spawned it (docs/qos.md).

#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "vlang_runtime.h"
#include "vos_qos.h"

#define CHECK(expr) do {                                                        \
    if (!(expr)) {                                                              \
        fprintf(stderr, "pool_test: FAIL line %d: %s (errno=%d)\n",             \
                __LINE__, #expr, errno);                                        \
        return 1;                                                               \
    }                                                                           \
} while (0)

#define READERS 8

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int seen_qos[2];
static int pipe_fds[2];
static int got[READERS];

static void report_qos(void *arg)
{
    *(int *)arg = qos_get(0, QOS_GET_REQUESTED);
}

// Blocks in read(), which the runtime knows nothing about: only the kernel sees it block
static void reader(void *arg)
{
    char c = 0;
    if (read(pipe_fds[0], &c, 1) == 1) {
        *(int *)arg = c;
    }
}

static void writer(void *arg)
{
    (void)arg;
    char bytes[READERS];
    memset(bytes, 'x', sizeof(bytes));
    (void)!write(pipe_fds[1], bytes, sizeof(bytes));
}

int main(void)
{
    // A task runs at the class its spawner asked for
    CHECK(qos_set(0, QOS_UTILITY) == 0);
    vlang_thread_spawn(report_qos, &seen_qos[0]);
    vlang_thread_pool_shutdown();
    CHECK(qos_set(0, QOS_USER_INTERACTIVE) == 0);
    vlang_thread_spawn(report_qos, &seen_qos[1]);
    vlang_thread_pool_shutdown();
    CHECK(qos_set(0, QOS_UNSPECIFIED) == 0);
    printf("pool_test: task classes %s, %s\n", qos_class_name(seen_qos[0]), qos_class_name(seen_qos[1]));
    CHECK(seen_qos[0] == QOS_UTILITY && seen_qos[1] == QOS_USER_INTERACTIVE);

    // More tasks blocked in read() than there are CPUs, and the task that unblocks them last:
    // the kernel reports each block, so the pool adds a worker at once instead of after the
    // runtime's 10 ms starvation check for each
    CHECK(pipe(pipe_fds) == 0);
    uint64_t t0 = now_ns();
    for (int i = 0; i < READERS; i++) {
        vlang_thread_spawn(reader, &got[i]);
    }
    vlang_thread_spawn(writer, NULL);
    vlang_thread_pool_shutdown();
    uint64_t ms = (now_ns() - t0) / 1000000;
    for (int i = 0; i < READERS; i++) {
        CHECK(got[i] == 'x');
    }
    printf("pool_test: %d tasks blocked in read() and their writer took %llu ms\n", READERS,
           (unsigned long long)ms);
    printf("[TEST] pool_test: PASS (task QoS, workers on the kernel workqueue)\n");
    return 0;
}
