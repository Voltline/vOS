// FILE: user/apps/wq_test.c
// Smoke test for kernel workqueues (Phase 27 N4b, docs/workqueue.md):
// automatic concurrency wakeup on block, manager poll/read events, explicit wake/target/timeout,
// and automatic cleanup on thread exit.

#define _GNU_SOURCE

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "vos_wq.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "wq_test:%d: FAIL: %s (errno=%d)\n", __LINE__, #cond, errno); \
        return 1; \
    } \
} while (0)

struct t1_ctx {
    int wq;
    int pipefd[2];
    volatile int b_parked;
    volatile int b_woke;
    volatile uint32_t b_reason;
    volatile int a_done;
};

static void *t1_worker_b(void *arg)
{
    struct t1_ctx *c = (struct t1_ctx *)arg;
    if (wq_ctl(c->wq, WQ_CTL_REGISTER, 0) != 0) {
        return (void *)1;
    }
    __atomic_store_n(&c->b_parked, 1, __ATOMIC_RELEASE);
    struct wq_event ev;
    memset(&ev, 0, sizeof(ev));
    if (wq_wait(c->wq, &ev, WQ_WAIT_PARK, 5000000000ULL) != 0) {
        wq_ctl(c->wq, WQ_CTL_UNREGISTER, 0);
        return (void *)2;
    }
    c->b_reason = ev.reason;
    __atomic_store_n(&c->b_woke, 1, __ATOMIC_RELEASE);
    char b = 'W';
    (void)!write(c->pipefd[1], &b, 1);
    wq_ctl(c->wq, WQ_CTL_UNREGISTER, 0);
    return NULL;
}

static void *t1_worker_a(void *arg)
{
    struct t1_ctx *c = (struct t1_ctx *)arg;
    if (wq_ctl(c->wq, WQ_CTL_REGISTER, 0) != 0) {
        return (void *)1;
    }
    char b = 0;
    ssize_t n = read(c->pipefd[0], &b, 1);
    wq_ctl(c->wq, WQ_CTL_UNREGISTER, 0);
    if (n != 1 || b != 'W') {
        return (void *)2;
    }
    __atomic_store_n(&c->a_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int test_concurrency_wake(void)
{
    struct t1_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    CHECK(pipe(ctx.pipefd) == 0);
    ctx.wq = wq_create(1, WQ_CLOEXEC);
    CHECK(ctx.wq >= 0);

    pthread_t tb, ta;
    CHECK(pthread_create(&tb, NULL, t1_worker_b, &ctx) == 0);
    while (!__atomic_load_n(&ctx.b_parked, __ATOMIC_ACQUIRE)) {
        usleep(5000);
    }
    usleep(30000); // Ensure worker B is asleep inside wq_wait()

    CHECK(pthread_create(&ta, NULL, t1_worker_a, &ctx) == 0);

    void *ra = NULL, *rb = NULL;
    CHECK(pthread_join(tb, &rb) == 0 && rb == NULL);
    CHECK(pthread_join(ta, &ra) == 0 && ra == NULL);
    CHECK(ctx.b_woke == 1);
    CHECK(ctx.b_reason == WQ_WAKE_CONCURRENCY);
    CHECK(ctx.a_done == 1);

    struct wq_event st;
    CHECK(wq_ctl(ctx.wq, WQ_CTL_STAT, (unsigned long)&st) == 0);
    CHECK(st.block_seq >= 1 && st.wake_seq >= 1);
    CHECK(st.registered == 0);

    close(ctx.pipefd[0]);
    close(ctx.pipefd[1]);
    close(ctx.wq);
    return 0;
}

struct t2_ctx {
    int wq;
    int pipefd[2];
    volatile int started;
};

static void *t2_worker(void *arg)
{
    struct t2_ctx *c = (struct t2_ctx *)arg;
    if (wq_ctl(c->wq, WQ_CTL_REGISTER, 0) != 0) {
        return (void *)1;
    }
    __atomic_store_n(&c->started, 1, __ATOMIC_RELEASE);
    char b = 0;
    (void)!read(c->pipefd[0], &b, 1);
    wq_ctl(c->wq, WQ_CTL_UNREGISTER, 0);
    return NULL;
}

static int test_manager_events(void)
{
    struct t2_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    CHECK(pipe(ctx.pipefd) == 0);
    ctx.wq = wq_create(1, WQ_CLOEXEC);
    CHECK(ctx.wq >= 0);

    pthread_t th;
    CHECK(pthread_create(&th, NULL, t2_worker, &ctx) == 0);
    while (!__atomic_load_n(&ctx.started, __ATOMIC_ACQUIRE)) {
        usleep(5000);
    }

    struct pollfd pf = {.fd = ctx.wq, .events = POLLIN};
    CHECK(poll(&pf, 1, 2000) == 1 && (pf.revents & POLLIN) != 0);
    struct wq_event ev;
    CHECK(read(ctx.wq, &ev, sizeof(ev)) == (ssize_t)sizeof(ev));
    CHECK((ev.reason & WQ_EV_BLOCK) != 0);
    CHECK(ev.block_seq >= 1);

    char b = 'G';
    CHECK(write(ctx.pipefd[1], &b, 1) == 1);
    CHECK(pthread_join(th, NULL) == 0);

    CHECK(poll(&pf, 1, 2000) == 1 && (pf.revents & POLLIN) != 0);
    struct wq_event ev2;
    CHECK(read(ctx.wq, &ev2, sizeof(ev2)) == (ssize_t)sizeof(ev2));
    CHECK((ev2.reason & WQ_EV_WAKE) != 0);
    CHECK(ev2.wake_seq >= 1);

    close(ctx.pipefd[0]);
    close(ctx.pipefd[1]);
    close(ctx.wq);
    return 0;
}

struct t3_ctx {
    int wq;
    volatile int parked_count;
};

static void *t3_parker(void *arg)
{
    struct t3_ctx *c = (struct t3_ctx *)arg;
    if (wq_ctl(c->wq, WQ_CTL_REGISTER, 0) != 0) {
        return (void *)1;
    }
    __atomic_add_fetch(&c->parked_count, 1, __ATOMIC_RELEASE);
    struct wq_event ev;
    int rc = wq_wait(c->wq, &ev, WQ_WAIT_PARK, 5000000000ULL);
    wq_ctl(c->wq, WQ_CTL_UNREGISTER, 0);
    if (rc != 0 || ev.reason != WQ_WAKE_WORK) {
        return (void *)2;
    }
    return NULL;
}

static void *t3_no_unreg(void *arg)
{
    int wq = *(int *)arg;
    if (wq_ctl(wq, WQ_CTL_REGISTER, 0) != 0) {
        return (void *)1;
    }
    return NULL; // Intentionally exit without unregistering
}

static int test_wake_timeout_exit(void)
{
    struct t3_ctx ctx = {.wq = wq_create(1, WQ_CLOEXEC), .parked_count = 0};
    CHECK(ctx.wq >= 0);

    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, t3_parker, &ctx) == 0);
    CHECK(pthread_create(&t2, NULL, t3_parker, &ctx) == 0);
    while (__atomic_load_n(&ctx.parked_count, __ATOMIC_ACQUIRE) < 2) {
        usleep(5000);
    }
    usleep(30000);
    CHECK(wq_ctl(ctx.wq, WQ_CTL_WAKE, 2) == 0);

    void *r1 = NULL, *r2 = NULL;
    CHECK(pthread_join(t1, &r1) == 0 && r1 == NULL);
    CHECK(pthread_join(t2, &r2) == 0 && r2 == NULL);

    // Timeout check in park mode.
    CHECK(wq_ctl(ctx.wq, WQ_CTL_REGISTER, 0) == 0);
    struct wq_event ev;
    errno = 0;
    CHECK(wq_wait(ctx.wq, &ev, WQ_WAIT_PARK, 20000000ULL) == -1 && errno == ETIMEDOUT);
    CHECK(wq_ctl(ctx.wq, WQ_CTL_UNREGISTER, 0) == 0);

    // Auto-cleanup when a registered thread exits without unregistering.
    pthread_t te;
    int wq_arg = ctx.wq;
    CHECK(pthread_create(&te, NULL, t3_no_unreg, &wq_arg) == 0);
    void *re = NULL;
    CHECK(pthread_join(te, &re) == 0 && re == NULL);
    struct wq_event st;
    for (int i = 0; i < 40; i++) {
        CHECK(wq_ctl(ctx.wq, WQ_CTL_STAT, (unsigned long)&st) == 0);
        if (st.registered == 0 && st.running == 0) {
            break;
        }
        usleep(10000);
    }
    CHECK(st.registered == 0 && st.running == 0);

    close(ctx.wq);
    return 0;
}

int main(void)
{
    if (test_concurrency_wake() != 0) {
        return 1;
    }
    if (test_manager_events() != 0) {
        return 1;
    }
    if (test_wake_timeout_exit() != 0) {
        return 1;
    }
    printf("[TEST] wq_test: PASS\n");
    return 0;
}
