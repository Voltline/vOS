// pool.c - the worker pool: one thread per worker but the first, which is the submitting
// thread. vt_pool_run hands out jobs from an atomic counter and returns when all are done.
// Idle threads sleep on a condition variable (a futex underneath), never spin.
#include "internal.h"

#include <stdlib.h>

struct vt_pool {
    vitra_device *dev;
    uint32_t threads;           // helper threads (workers - 1)
    pthread_t *tid;
    pthread_mutex_t lock;
    pthread_cond_t start, done;
    uint64_t generation;        // bumped for each run
    uint32_t running;           // helpers still in the current run
    bool quit;
    // The current run
    vt_job_fn fn;
    void *ctx;
    uint32_t count;
    _Atomic uint32_t next;
};

static void work(vt_pool *p, vt_worker *w)
{
    for (;;) {
        uint32_t job = atomic_fetch_add_explicit(&p->next, 1, memory_order_relaxed);
        if (job >= p->count) break;
        p->fn(p->ctx, job, w);
    }
}

typedef struct { vt_pool *pool; uint32_t index; } helper_arg;

static void *helper(void *arg)
{
    helper_arg a = *(helper_arg *)arg;
    free(arg);
    vt_pool *p = a.pool;
    vt_worker *w = &p->dev->worker[a.index];
    uint64_t seen = 0;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (!p->quit && p->generation == seen) pthread_cond_wait(&p->start, &p->lock);
        if (p->quit) break;
        seen = p->generation;
        pthread_mutex_unlock(&p->lock);
        work(p, w);
        pthread_mutex_lock(&p->lock);
        if (--p->running == 0) pthread_cond_signal(&p->done);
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
    pthread_cond_init(&p->done, NULL);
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
    p->fn = fn;
    p->ctx = ctx;
    p->count = count;
    atomic_store_explicit(&p->next, 0, memory_order_relaxed);
    p->running = p->threads;
    p->generation++;
    pthread_cond_broadcast(&p->start);
    pthread_mutex_unlock(&p->lock);
    work(p, &p->dev->worker[0]);
    pthread_mutex_lock(&p->lock);
    while (p->running > 0) pthread_cond_wait(&p->done, &p->lock);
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
