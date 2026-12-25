// pool.c - the worker pool: one thread per worker but the first, which is the submitting
// thread. vt_pool_run hands out jobs and returns when every job has finished. It does not wait
// for idle helpers to wake: a helper that wakes late finds no jobs left. Jobs are claimed from a
// ticket that holds the run's generation in its top half, so a helper still holding an old
// run's parameters can never claim a job of a newer run. Idle threads sleep on a condition
// variable (a futex underneath), never spin.
#include "internal.h"

#include <stdlib.h>

struct vt_pool {
    vitra_device *dev;
    uint32_t threads;           // helper threads (workers - 1)
    pthread_t *tid;
    pthread_mutex_t lock;
    pthread_cond_t start, finished;
    bool quit;
    // The current run, written under the lock
    uint32_t generation;
    vt_job_fn fn;
    void *ctx;
    uint32_t count;
    _Atomic uint64_t ticket;    // generation << 32 | next job
    _Atomic uint32_t done;      // jobs of this run that have finished
};

typedef struct { uint32_t generation, count; vt_job_fn fn; void *ctx; } run;

static void work(vt_pool *p, run r, vt_worker *w)
{
    for (;;) {
        uint64_t t = atomic_load_explicit(&p->ticket, memory_order_acquire);
        if ((uint32_t)(t >> 32) != r.generation || (uint32_t)t >= r.count) return;
        if (!atomic_compare_exchange_weak_explicit(&p->ticket, &t, t + 1, memory_order_acq_rel, memory_order_relaxed))
            continue;
        r.fn(r.ctx, (uint32_t)t, w);
        if (atomic_fetch_add_explicit(&p->done, 1, memory_order_acq_rel) + 1 == r.count) {
            pthread_mutex_lock(&p->lock);
            pthread_cond_signal(&p->finished);
            pthread_mutex_unlock(&p->lock);
        }
    }
}

typedef struct { vt_pool *pool; uint32_t index; } helper_arg;

static void *helper(void *arg)
{
    helper_arg a = *(helper_arg *)arg;
    free(arg);
    vt_pool *p = a.pool;
    vt_worker *w = &p->dev->worker[a.index];
    uint32_t seen = 0;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (!p->quit && p->generation == seen) pthread_cond_wait(&p->start, &p->lock);
        if (p->quit) break;
        seen = p->generation;
        run r = {p->generation, p->count, p->fn, p->ctx};
        pthread_mutex_unlock(&p->lock);
        work(p, r, w);
        pthread_mutex_lock(&p->lock);
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

vt_pool *vt_pool_create(vitra_device *dev, uint32_t threads)
{
    vt_pool *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->dev = dev;
    p->threads = threads > 0 ? threads - 1 : 0;
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->start, NULL);
    pthread_cond_init(&p->finished, NULL);
    p->tid = calloc(p->threads ? p->threads : 1, sizeof(pthread_t));
    if (!p->tid) { free(p); return NULL; }
    for (uint32_t i = 0; i < p->threads; i++) {
        helper_arg *a = malloc(sizeof(*a));
        if (!a) { p->threads = i; break; }
        a->pool = p;
        a->index = i + 1;
        if (pthread_create(&p->tid[i], NULL, helper, a) != 0) { free(a); p->threads = i; break; }
    }
    return p;
}

void vt_pool_run(vt_pool *p, uint32_t count, vt_job_fn fn, void *ctx)
{
    if (count == 0) return;
    if (p->threads == 0 || count == 1) {
        for (uint32_t i = 0; i < count; i++) fn(ctx, i, &p->dev->worker[0]);
        return;
    }
    pthread_mutex_lock(&p->lock);
    p->generation++;
    if (p->generation == 0) p->generation = 1;     // 0 is what helpers start out having seen
    p->fn = fn;
    p->ctx = ctx;
    p->count = count;
    atomic_store_explicit(&p->done, 0, memory_order_relaxed);
    atomic_store_explicit(&p->ticket, (uint64_t)p->generation << 32, memory_order_release);
    run r = {p->generation, count, fn, ctx};
    pthread_cond_broadcast(&p->start);
    pthread_mutex_unlock(&p->lock);
    work(p, r, &p->dev->worker[0]);
    if (atomic_load_explicit(&p->done, memory_order_acquire) == count) return;
    pthread_mutex_lock(&p->lock);
    while (atomic_load_explicit(&p->done, memory_order_acquire) < count) pthread_cond_wait(&p->finished, &p->lock);
    pthread_mutex_unlock(&p->lock);
}

void vt_pool_destroy(vt_pool *p)
{
    if (!p) return;
    pthread_mutex_lock(&p->lock);
    p->quit = true;
    pthread_cond_broadcast(&p->start);
    pthread_mutex_unlock(&p->lock);
    for (uint32_t i = 0; i < p->threads; i++) pthread_join(p->tid[i], NULL);
    free(p->tid);
    free(p);
}
