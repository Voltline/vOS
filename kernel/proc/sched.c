// FILE: kernel/proc/sched.c
// SMP scheduler: context switching, sleep/wakeup, timeouts, FPU state, and sleeping locks

#include "proc_internal.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"
#include "trace.h"
#include "epoll.h"
#include "workqueue.h"

struct spinlock proc_lock = SPINLOCK_INIT("proc");
static uint64_t poll_generation = 0;
static uint64_t load_average[3];
static uint64_t next_load_tick;
static uint64_t context_switches;
static uint64_t next_deadline = NO_DEADLINE; // Earliest deadline of all sleepers and timers


#define SCHED_FIFO 1
#define SCHED_RR   2

// ===== Run queues: EEVDF for ordinary threads, priorities for real-time ones =====
//
// Each hart has a queue of the runnable threads waiting for it; the running thread is in none.
// Among real-time threads the highest priority goes first. Ordinary threads share what is left
// by Earliest Eligible Virtual Deadline First: a thread's vruntime advances by its run time
// scaled by NICE0_WEIGHT / weight, and its deadline is one slice beyond it. A thread is
// eligible when its vruntime is at most the queue's weighted average V (it has been owed time),
// and the eligible thread with the earliest deadline runs. A thread that leaves a queue keeps
// its lag (V - vruntime), so sleeping neither earns nor loses time, and a thread woken with
// time owed gets an early deadline and preempts the running one.
//
// QoS (kernel/include/qos.h) adds a level above that: each hart's ordinary threads are grouped
// in bands by QoS class, and the bands are scheduled by EEVDF too, as entities with a fixed
// weight and slice of their own. A hart picks the band first (the eligible one with the
// earliest band deadline), then the thread within it as above, with the averages taken over
// that band's threads only. So a band's share of a busy hart depends on the bands present, not
// on the nice values inside them, and nice cannot carry a thread past another band. When only
// one band is present (every thread unspecified, as with Linux programs), the band level always
// picks it and scheduling is what it was without QoS.

#define NICE0_WEIGHT  1024
#define IDLE_WEIGHT   3 // SCHED_IDLE, as Linux: below nice 19's 15

#define SCHED_OTHER 0
#define SCHED_BATCH 3
#define SCHED_IDLE  5
#define SLICE_NS      3000000ULL  // One slice of virtual time for a nice-0 default-band thread
#define LAG_LIMIT_NS  10000000ULL // Lag is kept within one scheduler tick either way
#define RR_QUANTUM_NS 10000000ULL // sched_rr_get_interval() reports the same
#define MIN_RUN_NS    1000000ULL  // A woken thread preempts an ordinary one only after this

// Linux's table: each nice level is about 10% of CPU time from the next
static const uint32_t nice_weight[40] = {
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
    9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
    1024,  820,   655,   526,   423,   335,   272,   215,   172,   137,
    110,   87,    70,    56,    45,    36,    29,    23,    18,    15,
};

// The bands, background to user-interactive: their weights against the default band's 1024
// (which they share a hart by, whatever the nice values inside them), and the slice of a
// nice-0 thread in each, which sets how soon a thread woken in that band runs (shorter in the
// bands the user waits on, longer for throughput in the others).
static const uint32_t band_weight[QOS_BANDS] = {32, 256, NICE0_WEIGHT, 3072, 8192};
static const uint64_t band_slice[QOS_BANDS] = {
    12000000ULL, 6000000ULL, SLICE_NS, 2000000ULL, 1000000ULL,
};

struct runq {
    struct process *head, *tail; // In arrival order (which real-time threads go by)
    int nr;
    int nr_rt; // Of them real-time, for the tick's look without proc_lock
    // Per band: rises with the least vruntime of the band's threads, the base of its averages
    uint64_t min_vruntime[QOS_BANDS];
    // The bands as EEVDF entities: virtual runtime (real time scaled by NICE0_WEIGHT / the
    // band's weight), the lag a band keeps while it has no thread here, and the base of the
    // bands' average (rising with the least virtual runtime of the bands present)
    uint64_t band_vruntime[QOS_BANDS];
    int64_t band_lag[QOS_BANDS];
    uint64_t band_base;
};

static struct runq runqs[SMP_MAX_HARTS];

// Real-time throttling, Linux's default: real-time threads get at most 950 ms of each second on
// a hart while an ordinary thread waits there (sched_rt_runtime_us), so that a runaway SCHED_FIFO
// thread cannot starve init or a shell. With no ordinary thread waiting they keep running.
#define RT_PERIOD_NS  1000000000ULL
#define RT_RUNTIME_NS 950000000ULL
static uint64_t rt_window_start[SMP_MAX_HARTS];
static uint64_t rt_used[SMP_MAX_HARTS];

static bool rt_throttled(uint64_t h)
{
    uint64_t now = monotonic_ns();
    if (now - rt_window_start[h] >= RT_PERIOD_NS) {
        rt_window_start[h] = now;
        rt_used[h] = 0;
    }
    return rt_used[h] >= RT_RUNTIME_NS;
}
// When a hart must look again at a preemption it put off (timebase ticks, 0: none)
static uint64_t protect_until[SMP_MAX_HARTS];
static void arm_timer_locked(void);

static bool may_run_on(const struct process *p, uint64_t h)
{
    return p->cpu_mask == 0 || (p->cpu_mask & (1UL << h));
}

static bool may_run_here(const struct process *p)
{
    return may_run_on(p, smp_hartid());
}

static uint64_t weight_of(const struct process *p)
{
    if (p->policy == SCHED_IDLE) {
        return IDLE_WEIGHT;
    }
    int nice = p->nice;
    nice = nice < -20 ? -20 : nice > 19 ? 19 : nice;
    return nice_weight[nice + 20];
}

static uint64_t scaled(uint64_t ns, const struct process *p)
{
    return ns * NICE0_WEIGHT / weight_of(p);
}

static bool fair(const struct process *p)
{
    return p->rt_priority == 0;
}

static int band_of(const struct process *p)
{
    return qos_band(p->qos_eff);
}

// A slice of `p`'s band, in `p`'s virtual time
static uint64_t slice_of(const struct process *p)
{
    return scaled(band_slice[band_of(p)], p);
}

// A slice of band `b`, in the band's virtual time
static uint64_t band_slice_scaled(int b)
{
    return band_slice[b] * NICE0_WEIGHT / band_weight[b];
}

static int64_t vdiff(uint64_t a, uint64_t b) // a - b, for virtual times that may wrap
{
    return (int64_t)(a - b);
}

// Hart `h`'s current thread when it is an ordinary one outside the queue. During a switch
// that is the thread leaving, so that its lag is measured with it in the average.
static struct process *fair_current(uint64_t h)
{
    struct cpu *c = smp_cpu_by_id(h);
    struct process *cur = c->current;
    return cur && cur != c->idle && cur->rq_hart == 0 && fair(cur) ? cur : NULL;
}

// The bands with an ordinary thread on hart `h` (waiting or running), but `skip`, as a mask
static unsigned bands_present(uint64_t h, const struct process *skip)
{
    unsigned mask = 0;
    struct process *cur = fair_current(h);
    if (cur && cur != skip) {
        mask |= 1U << band_of(cur);
    }
    for (struct process *q = runqs[h].head; q; q = q->rq_next) {
        if (q != skip && fair(q)) {
            mask |= 1U << band_of(q);
        }
    }
    return mask;
}

// The weighted average virtual runtime of hart `h`'s bands in `mask`
static uint64_t avg_band_vruntime(uint64_t h, unsigned mask)
{
    struct runq *rq = &runqs[h];
    if (!mask) {
        return rq->band_base;
    }
    uint64_t base = rq->band_base;
    int64_t sum = 0;
    uint64_t total = 0;
    bool any = false;
    uint64_t least = 0;
    for (int b = 0; b < QOS_BANDS; b++) {
        if (mask & (1U << b)) {
            sum += vdiff(rq->band_vruntime[b], base) * (int64_t)band_weight[b];
            total += band_weight[b];
            if (!any || vdiff(rq->band_vruntime[b], least) < 0) {
                least = rq->band_vruntime[b];
            }
            any = true;
        }
    }
    if (vdiff(least, rq->band_base) > 0) {
        rq->band_base = least;
    }
    return base + (uint64_t)(sum / (int64_t)total);
}

// The weighted average vruntime V of band `b`'s ordinary threads on hart `h`, the running one
// included, but `skip` (a thread being placed, which may be the running one)
static uint64_t avg_vruntime(uint64_t h, int b, const struct process *skip)
{
    struct runq *rq = &runqs[h];
    uint64_t base = rq->min_vruntime[b];
    int64_t sum = 0;
    uint64_t total = 0;
    bool any = false;
    uint64_t least = 0;
    struct process *cur = fair_current(h);
    for (struct process *q = rq->head;; q = q->rq_next) {
        struct process *e = q ? q : cur;
        if (!e) {
            break;
        }
        if (e != skip && fair(e) && band_of(e) == b) {
            uint64_t w = weight_of(e);
            sum += vdiff(e->vruntime, base) * (int64_t)w;
            total += w;
            if (!any || vdiff(e->vruntime, least) < 0) {
                least = e->vruntime;
            }
            any = true;
        }
        if (!q) {
            break;
        }
    }
    if (!any) {
        return base;
    }
    if (vdiff(least, rq->min_vruntime[b]) > 0) {
        rq->min_vruntime[b] = least;
    }
    return base + (uint64_t)(sum / (int64_t)total);
}

static void rq_add(struct process *p, uint64_t h, bool front)
{
    struct runq *rq = &runqs[h];
    p->rq_hart = (int)h + 1;
    if (front) {
        p->rq_prev = NULL;
        p->rq_next = rq->head;
        if (rq->head) {
            rq->head->rq_prev = p;
        } else {
            rq->tail = p;
        }
        rq->head = p;
    } else {
        p->rq_next = NULL;
        p->rq_prev = rq->tail;
        if (rq->tail) {
            rq->tail->rq_next = p;
        } else {
            rq->head = p;
        }
        rq->tail = p;
    }
    __atomic_store_n(&rq->nr, rq->nr + 1, __ATOMIC_RELAXED);
    if (!fair(p)) {
        __atomic_store_n(&rq->nr_rt, rq->nr_rt + 1, __ATOMIC_RELAXED);
    }
}

static void rq_remove(struct process *p)
{
    struct runq *rq = &runqs[p->rq_hart - 1];
    if (p->rq_prev) {
        p->rq_prev->rq_next = p->rq_next;
    } else {
        rq->head = p->rq_next;
    }
    if (p->rq_next) {
        p->rq_next->rq_prev = p->rq_prev;
    } else {
        rq->tail = p->rq_prev;
    }
    p->rq_next = p->rq_prev = NULL;
    p->rq_hart = 0;
    __atomic_store_n(&rq->nr, rq->nr - 1, __ATOMIC_RELAXED);
    if (!fair(p)) {
        __atomic_store_n(&rq->nr_rt, rq->nr_rt - 1, __ATOMIC_RELAXED);
    }
}

// Remember how far `p` is from hart `h`'s average as it leaves (to sleep or for another hart).
// If `p` is the last thread of its band on the hart, the band keeps its lag as well.
static void save_lag(struct process *p, uint64_t h)
{
    if (!fair(p)) {
        return;
    }
    int b = band_of(p);
    int64_t lag = vdiff(avg_vruntime(h, b, NULL), p->vruntime);
    int64_t limit = (int64_t)scaled(LAG_LIMIT_NS, p);
    p->lag = lag > limit ? limit : lag < -limit ? -limit : lag;
    if (!(bands_present(h, p) & (1U << b))) {
        struct runq *rq = &runqs[h];
        int64_t blag = vdiff(avg_band_vruntime(h, bands_present(h, NULL)), rq->band_vruntime[b]);
        int64_t blimit = (int64_t)(LAG_LIMIT_NS * NICE0_WEIGHT / band_weight[b]);
        rq->band_lag[b] = blag > blimit ? blimit : blag < -blimit ? -blimit : blag;
    }
}

// Give `p` a vruntime in hart `h`'s queue: its kept lag behind its band's average (none if
// new). If its band has no other thread there, place the band first, by the band's kept lag
// behind the bands' average.
static void place(struct process *p, uint64_t h)
{
    if (!fair(p)) {
        return;
    }
    int b = band_of(p);
    unsigned others = bands_present(h, p);
    if (!(others & (1U << b))) {
        struct runq *rq = &runqs[h];
        rq->band_vruntime[b] = avg_band_vruntime(h, others) - (uint64_t)(others ? rq->band_lag[b] : 0);
        if (!others) {
            rq->band_base = rq->band_vruntime[b];
        }
    }
    int64_t lag = p->placed ? p->lag : 0;
    p->vruntime = avg_vruntime(h, b, p) - (uint64_t)lag;
    p->vdeadline = p->vruntime + slice_of(p);
    p->placed = true;
}

// Charge the running thread `p` for the time since it was last charged.
static void update_curr(struct process *p)
{
    uint64_t now = monotonic_ns();
    uint64_t ran = now - p->exec_start;
    p->exec_start = now;
    if (!fair(p)) {
        p->rr_used += ran;
        rt_used[smp_hartid()] += ran; // Charged where it ran: update_curr() runs on its hart
        return;
    }
    p->vruntime += scaled(ran, p);
    int b = band_of(p);
    runqs[smp_hartid()].band_vruntime[b] += ran * NICE0_WEIGHT / band_weight[b];
    if (vdiff(p->vruntime, p->vdeadline) >= 0) {
        p->vdeadline = p->vruntime + slice_of(p); // A new slice
    }
}

// Hart `h`'s next thread, still in its queue, or NULL if the queue is empty.
// Whether hart `h` may run `q` now: not while another hart is still switching away from it
static bool pickable(const struct process *q, uint64_t h)
{
    return !__atomic_load_n(&q->on_cpu, __ATOMIC_ACQUIRE) || smp_cpu_by_id(h)->current == q;
}

static struct process *pick_locked(uint64_t h)
{
    struct runq *rq = &runqs[h];
    struct process *best = NULL;
    bool fair_waiting = false;
    // One pass over the queue (and the running ordinary thread) gathers what the choice needs:
    // the real-time candidate, the bands present and pickable, and each band's weighted virtual
    // runtime, so that a long queue is walked twice in all rather than once per question.
    unsigned pickable_bands = 0, present = 0, seen = 0;
    int64_t band_sum[QOS_BANDS] = {0};
    uint64_t band_total[QOS_BANDS] = {0};
    uint64_t band_least[QOS_BANDS] = {0};
    struct process *cur = fair_current(h);
    for (struct process *q = rq->head;; q = q->rq_next) {
        struct process *e = q ? q : cur;
        if (!e) {
            break;
        }
        if (fair(e)) {
            int b = band_of(e);
            uint64_t w = weight_of(e);
            present |= 1U << b;
            band_sum[b] += vdiff(e->vruntime, rq->min_vruntime[b]) * (int64_t)w;
            band_total[b] += w;
            if (!(seen & (1U << b)) || vdiff(e->vruntime, band_least[b]) < 0) {
                band_least[b] = e->vruntime;
            }
            seen |= 1U << b;
        }
        if (!q) {
            break;
        }
        if (!pickable(q, h)) {
            continue;
        }
        if (fair(q)) {
            fair_waiting = true;
            pickable_bands |= 1U << band_of(q);
        }
        if (q->rt_priority > (best ? best->rt_priority : 0)) {
            best = q; // The first of the highest priority
        }
    }
    if (best && fair_waiting && rt_throttled(h)) {
        best = NULL; // Real-time threads used up this second's share: an ordinary one runs
    }
    if (best || !rq->head) {
        return best;
    }
    // The band: of those with a thread that may run here now, the eligible one (its virtual
    // runtime at most the bands' average) with the earliest band deadline
    if (!pickable_bands) {
        return NULL;
    }
    uint64_t bv = avg_band_vruntime(h, present);
    int band = -1;
    int least_band = -1;
    for (int b = QOS_BANDS - 1; b >= 0; b--) { // Ties go to the more important band
        if (!(pickable_bands & (1U << b))) {
            continue;
        }
        uint64_t vr = rq->band_vruntime[b];
        if (vdiff(vr, bv) <= 0 &&
            (band < 0 || vdiff(vr + band_slice_scaled(b),
                               rq->band_vruntime[band] + band_slice_scaled(band)) < 0)) {
            band = b;
        }
        if (least_band < 0 || vdiff(vr, rq->band_vruntime[least_band]) < 0) {
            least_band = b;
        }
    }
    band = band >= 0 ? band : least_band;
    // The band's weighted average V, as avg_vruntime() computes it
    uint64_t v = rq->min_vruntime[band];
    if (seen & (1U << band)) {
        v += (uint64_t)(band_sum[band] / (int64_t)band_total[band]);
        if (vdiff(band_least[band], rq->min_vruntime[band]) > 0) {
            rq->min_vruntime[band] = band_least[band];
        }
    }
    struct process *least = NULL;
    for (struct process *q = rq->head; q; q = q->rq_next) {
        if (!pickable(q, h) || !fair(q) || band_of(q) != band) {
            continue; // Real-time threads are here only when throttled: not this time
        }
        if (vdiff(q->vruntime, v) <= 0 && (!best || vdiff(q->vdeadline, best->vdeadline) < 0)) {
            best = q;
        }
        if (!least || vdiff(q->vruntime, least->vruntime) < 0) {
            least = q;
        }
    }
    return best ? best : least; // Someone is always eligible, but for rounding
}

static bool hart_idle(uint64_t h)
{
    struct cpu *c = smp_cpu_by_id(h);
    return c->current == c->idle && runqs[h].nr == 0;
}

// The hart `p` should wait for: the one it last ran on if that is idle (its cache is warm),
// else any idle hart, else (for a real-time thread) the hart running the least important
// thread below it, else the hart it last ran on, else the allowed hart with the shortest queue.
static uint64_t select_hart(const struct process *p)
{
    uint64_t me = smp_hartid();
    uint64_t prev = p->last_hart ? (uint64_t)p->last_hart - 1 : me;
    bool prev_ok = smp_cpu_by_id(prev)->online && may_run_on(p, prev);
    if (prev_ok && hart_idle(prev)) {
        return prev;
    }
    int found = -1;
    for (uint64_t h = 0; h < SMP_MAX_HARTS && found < 0; h++) {
        if (smp_cpu_by_id(h)->online && may_run_on(p, h) && hart_idle(h)) {
            found = (int)h;
        }
    }
    if (found < 0 && !fair(p)) {
        // Take the hart of the least important thread below it, the one it ran on if it ties
        int lowest = p->rt_priority;
        for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
            struct cpu *c = smp_cpu_by_id(h);
            if (c->online && may_run_on(p, h) && c->current &&
                (c->current->rt_priority < lowest || (h == prev && found >= 0 && c->current->rt_priority == lowest))) {
                lowest = c->current->rt_priority;
                found = (int)h;
            }
        }
    }
    if (found < 0) {
        // Every allowed hart is busy: the one it ran on, unless another's queue is much shorter
        for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
            if (smp_cpu_by_id(h)->online && may_run_on(p, h) &&
                (found < 0 || runqs[h].nr + 1 < runqs[found].nr)) {
                found = (int)h;
            }
        }
        if (prev_ok && (found < 0 || runqs[prev].nr <= runqs[found].nr + 1)) {
            found = (int)prev;
        }
    }
    return found >= 0 ? (uint64_t)found : me;
}

// `p` waits in hart `h`'s queue now: wake the hart if it is parked, or have it switch if `p`
// should run before its current thread (a higher real-time priority, or an earlier deadline).
static void kick_locked(struct process *p, uint64_t h)
{
    struct cpu *c = smp_cpu_by_id(h);
    bool remote = h != smp_hartid();
    if (c->idle_waiting) {
        c->idle_waiting = false;
        if (remote) {
            smp_send_ipi(1UL << h);
        }
        return;
    }
    struct process *cur = c->current;
    if (!cur || cur == c->idle) {
        return; // Its idle loop is about to look at the queue
    }
    bool preempt = p->rt_priority > cur->rt_priority;
    if (fair(p) && fair(cur)) {
        int bp = band_of(p);
        int bc = band_of(cur);
        const struct runq *rq = &runqs[h];
        preempt = bp == bc ? vdiff(p->vdeadline, cur->vdeadline) < 0
                           : vdiff(rq->band_vruntime[bp] + band_slice_scaled(bp),
                                   rq->band_vruntime[bc] + band_slice_scaled(bc)) < 0;
        // As Linux: SCHED_IDLE and SCHED_BATCH threads do not preempt on waking, and any other
        // ordinary thread preempts a SCHED_IDLE one
        if (p->policy == SCHED_IDLE || p->policy == SCHED_BATCH) {
            preempt = cur->policy == SCHED_IDLE && p->policy != SCHED_IDLE;
        } else if (cur->policy == SCHED_IDLE) {
            preempt = true;
        }
    }
    if (preempt) {
        c->resched = true;
        if (remote) {
            smp_send_ipi(1UL << h);
        }
    }
}

// Put the runnable `p`, which is in no queue and running nowhere, in the right hart's queue.
static void enqueue_locked(struct process *p)
{
    uint64_t h = select_hart(p);
    place(p, h);
    rq_add(p, h, false);
    kick_locked(p, h);
}

// Move a waiting thread from the longest queue that has one allowed on hart `h` (which has
// `want` fewer than that queue) to `h`'s queue. Returns whether one moved.
static bool steal_locked(uint64_t h, int want)
{
    int victim = -1;
    for (uint64_t v = 0; v < SMP_MAX_HARTS; v++) {
        if (v != h && runqs[v].nr >= runqs[h].nr + want &&
            (victim < 0 || runqs[v].nr > runqs[victim].nr)) {
            for (struct process *q = runqs[v].head; q; q = q->rq_next) {
                if (may_run_on(q, h) && !__atomic_load_n(&q->on_cpu, __ATOMIC_ACQUIRE)) {
                    victim = (int)v;
                    break;
                }
            }
        }
    }
    if (victim < 0) {
        return false;
    }
    for (struct process *q = runqs[victim].tail; q; q = q->rq_prev) { // The coldest cache
        if (may_run_on(q, h) && !__atomic_load_n(&q->on_cpu, __ATOMIC_ACQUIRE)) {
            save_lag(q, (uint64_t)victim);
            rq_remove(q);
            place(q, h);
            rq_add(q, h, false);
            return true;
        }
    }
    return false;
}

// ===== Wait queues =====
//
// Sleepers wait in the queue of their channel's hash bucket, in the order they went to sleep,
// so a wake-up looks only at the threads that may wait for it, and futex waiters wake first in,
// first out. Sleepers with a deadline are also in one list, which the tick checks.

#define WAITQ_BUCKETS 256

static struct process *waitq_head[WAITQ_BUCKETS], *waitq_tail[WAITQ_BUCKETS];
static struct process *timed_head, *timed_tail; // Sorted by wake_time, earliest first

static unsigned waitq_hash(uint64_t chan)
{
    chan ^= chan >> 29;
    chan *= 0x9E3779B97F4A7C15ULL;
    return (unsigned)(chan >> 56);
}

static void waitq_add(struct process *p, uint64_t chan)
{
    unsigned b = waitq_hash(chan);
    p->wait_chan = chan;
    p->wq_bucket = (int)b + 1;
    p->wq_next = NULL;
    p->wq_prev = waitq_tail[b];
    if (waitq_tail[b]) {
        waitq_tail[b]->wq_next = p;
    } else {
        waitq_head[b] = p;
    }
    waitq_tail[b] = p;
}

static void waitq_remove(struct process *p)
{
    if (!p->wq_bucket) {
        return;
    }
    unsigned b = (unsigned)p->wq_bucket - 1;
    if (p->wq_prev) {
        p->wq_prev->wq_next = p->wq_next;
    } else {
        waitq_head[b] = p->wq_next;
    }
    if (p->wq_next) {
        p->wq_next->wq_prev = p->wq_prev;
    } else {
        waitq_tail[b] = p->wq_prev;
    }
    p->wq_next = p->wq_prev = NULL;
    p->wq_bucket = 0;
}

// Insert in deadline order. The search starts at the latest deadline, where most new ones go,
// so that the tick needs to look only at the front of the list.
static void timed_add(struct process *p)
{
    p->timed = true;
    struct process *before = timed_tail;
    while (before && before->wake_time > p->wake_time) {
        before = before->tm_prev;
    }
    p->tm_prev = before;
    p->tm_next = before ? before->tm_next : timed_head;
    if (p->tm_next) {
        p->tm_next->tm_prev = p;
    } else {
        timed_tail = p;
    }
    if (before) {
        before->tm_next = p;
    } else {
        timed_head = p;
    }
}

static void timed_remove(struct process *p)
{
    if (!p->timed) {
        return;
    }
    if (p->tm_prev) {
        p->tm_prev->tm_next = p->tm_next;
    } else {
        timed_head = p->tm_next;
    }
    if (p->tm_next) {
        p->tm_next->tm_prev = p->tm_prev;
    } else {
        timed_tail = p->tm_prev;
    }
    p->tm_next = p->tm_prev = NULL;
    p->timed = false;
}

// A sleeper's deadline changed (the clock was set): move it to its new place.
void sched_retime_locked(struct process *p)
{
    if (p->timed) {
        timed_remove(p);
        timed_add(p);
    }
}

// The sleepers on `chan`, oldest first: `q` must not be used after it is woken, so take `next`
// first. Threads of other channels in the bucket are skipped.
#define for_each_waiter(q, next, chan)                                                           \
    for (struct process *q = waitq_head[waitq_hash(chan)], *next = q ? q->wq_next : NULL; q;     \
         q = next, next = q ? q->wq_next : NULL)                                                  \
        if (q->state == PROC_SLEEPING && q->wait_chan == (chan))

// Whether `p` is still some hart's current thread (it has not switched away yet).
static bool on_hart(const struct process *p)
{
    return p->last_hart && smp_cpu_by_id((uint64_t)p->last_hart - 1)->current == p;
}

static void proc_account_as(struct process *p, enum cpu_time kind)
{
    struct cpu *c = smp_cpu();
    uint64_t now = arch_time();
    uint64_t spent = now - c->time_mark;
    c->time_mark = now;
    if (kind == TIME_IDLE) {
        c->time_idle += spent;
    } else if (kind == TIME_USER) {
        c->time_user += spent;
        p->utime += spent;
        __atomic_fetch_add(&p->group->utime, spent, __ATOMIC_RELAXED);
    } else {
        c->time_sys += spent;
        p->stime += spent;
        __atomic_fetch_add(&p->group->stime, spent, __ATOMIC_RELAXED);
    }
}

void proc_account(enum cpu_time kind)
{
    proc_account_as(proc_current(), kind);
}

// Switch away from the current process, whose state the caller has already updated.
// proc_lock must be the only spinlock held.
// The thread each hart is switching away from, for the context it switches to
static struct process *switched_from[SMP_MAX_HARTS];

// Right after a switch, on the context switched to: the one switched away from is free to run
// elsewhere now that its registers are saved
static void finish_switch(void)
{
    struct process *from = switched_from[smp_hartid()];
    __atomic_store_n(&from->on_cpu, false, __ATOMIC_RELEASE);
}

void sched_switch_locked(void)
{
    struct cpu *c = smp_cpu();
    uint64_t h = smp_hartid();
    struct process *prev = c->current;
    bool preempted = prev->state == PROC_RUNNING;
    bool yielding = prev->yielded;
    if (prev != c->idle) {
        update_curr(prev);
        if (prev->state == PROC_RUNNING || prev->state == PROC_RUNNABLE) {
            // Still runnable (or woken again before it switched away): back in a queue
            prev->state = PROC_RUNNABLE;
            bool front = false;
            if (!fair(prev)) {
                bool expired = prev->policy == SCHED_RR && prev->rr_used >= RR_QUANTUM_NS;
                if (expired || prev->yielded || !preempted) {
                    prev->rr_used = 0;
                } else {
                    front = true; // A preempted real-time thread keeps its place
                }
            } else if (prev->yielded) {
                prev->vdeadline = prev->vruntime + slice_of(prev);
                uint64_t v = avg_vruntime(h, band_of(prev), NULL);
                if (vdiff(prev->vruntime, v) < 0) {
                    prev->vruntime = v; // Give up what it is owed
                    prev->vdeadline = prev->vruntime + slice_of(prev);
                }
            }
            prev->yielded = false;
            if (!may_run_here(prev)) {
                save_lag(prev, h);
                enqueue_locked(prev); // Its affinity changed: wait for an allowed hart
            } else {
                if (!prev->placed) {
                    place(prev, h);
                }
                rq_add(prev, h, front);
            }
        } else {
            save_lag(prev, h); // Going to sleep, stop, or exit
            prev->yielded = false;
        }
    }
    // A thread handed this hart (sched_handoff_locked) runs first, if it still waits here and
    // no real-time thread does
    struct process *next = c->handoff;
    c->handoff = NULL;
    if (next && (next->rq_hart != (int)h + 1 || next->state != PROC_RUNNABLE || !fair(next) ||
                 !pickable(next, h) || runqs[h].nr_rt != 0)) {
        next = NULL;
    }
    if (!next) {
        next = pick_locked(h);
    }
    if (!next && steal_locked(h, 1)) {
        next = pick_locked(h);
    }
    if (next && next != prev && preempted && prev != c->idle && fair(prev) && fair(next) &&
        !yielding) {
        // Run to parity: an ordinary thread keeps the hart for MIN_RUN_NS after it got it, so
        // that a stream of wake-ups (every poller, on every change) cannot make it thrash.
        uint64_t ran = monotonic_ns() - prev->picked_ns;
        if (ran < MIN_RUN_NS && (prev->policy != SCHED_IDLE || next->policy == SCHED_IDLE)) {
            next = prev;
            protect_until[h] = arch_time() + arch_ns_to_ticks(MIN_RUN_NS - ran) + 1;
            arm_timer_locked();
        }
    }
    if (next) {
        rq_remove(next);
    } else {
        next = c->idle;
    }
    if (c->noff != 1) {
        PANIC("sched_switch: pid %d switched with %d locks held", prev->pid, c->noff);
    }

    if (prev != c->idle && prev != next) {
        if (preempted) {
            prev->nivcsw++;
            prev->group->nivcsw++;
        } else {
            prev->nvcsw++;
            prev->group->nvcsw++;
        }
    }
    if (next != prev) {
        protect_until[h] = 0;
        bool to_idle = next == c->idle;
        TRACE(TRACE_SWITCH, to_idle ? 0 : next->pid, to_idle ? 0 : next->tgid,
              prev->state == PROC_RUNNABLE ? 0 : prev->state);
    }
    next->state = PROC_RUNNING;
    c->current = next;
    if (prev == c->idle && next != prev) {
        // A parked secondary can have a deferred maintenance tick. Never
        // let its first runnable thread inherit the longer quantum.
        uint64_t due = arch_time() + ARCH_TICK_INTERVAL;
        if (due < c->next_tick) {
            c->next_tick = due;
            arm_timer_locked();
        }
    }
    c->resched = false;
    if (next != c->idle) {
        next->exec_start = monotonic_ns();
        if (next != prev) {
            next->picked_ns = next->exec_start;
        }
        next->last_hart = (int)h + 1;
    }
    if (next == prev) {
        return;
    }
    c->in_user = false;
    context_switches++;
    proc_account_as(prev, prev == c->idle ? TIME_IDLE : TIME_SYS);
    if (next != c->idle) {
        timers_switch_in_locked(next); // After charging `prev`, whose time `next` must not get
    }

    // The rest runs without proc_lock, with interrupts still off: `prev` stays on_cpu until
    // the context that runs next on this hart clears it, so no other hart runs it before its
    // registers are saved, and `next` was on_cpu-free when picked.
    __atomic_store_n(&next->on_cpu, true, __ATOMIC_RELAXED);
    switched_from[h] = prev;
    // The interrupt-enable state belongs to the interrupted context, not the hart.
    bool intena = c->intena;
    push_off();
    spin_unlock(&proc_lock);
    if (prev != c->idle) {
        arch_fp_save(prev->fp);
        if (prev->vec) {
            arch_vec_save(prev->vec);
        }
    }
    if (next != c->idle) {
        arch_fp_restore(next->fp);
        arch_vec_restore(next->vec); // NULL: the vector unit traps until first use
    }
    vmm_switch(next->root_pt);
    arch_switch_context(&prev->ctx, &next->ctx);
    finish_switch();
    spin_lock(&proc_lock);
    pop_off();
    smp_cpu()->intena = intena;
}

void sched_finish_first_switch(void)
{
    finish_switch();
    pop_off();
}

void sched_wait_off_cpu_locked(struct process *p)
{
    while (__atomic_load_n(&p->on_cpu, __ATOMIC_ACQUIRE)) {
        spin_unlock(&proc_lock);
        while (__atomic_load_n(&p->on_cpu, __ATOMIC_ACQUIRE)) {
            __asm__ __volatile__("" ::: "memory");
        }
        spin_lock(&proc_lock);
    }
}

void proc_yield(void)
{
    spin_lock(&proc_lock);
    sched_switch_locked();
    spin_unlock(&proc_lock);
}

// Make this hart's timer interrupt for its next scheduler tick or the earliest deadline.
static void arm_timer_locked(void)
{
    struct cpu *c = smp_cpu();
    uint64_t at = arch_ns_to_ticks(next_deadline) + 1;
    at = at < c->next_tick ? at : c->next_tick;
    uint64_t protect = protect_until[smp_hartid()];
    at = protect && protect < at ? protect : at;
    if (at < c->timer_at) {
        c->timer_at = at;
        arch_timer_set(at);
    }
}

void sched_deadline_locked(uint64_t deadline)
{
    if (deadline < next_deadline) {
        __atomic_store_n(&next_deadline, deadline, __ATOMIC_RELAXED);
        arm_timer_locked();
    }
}

bool proc_run_one(void)
{
    struct cpu *c = smp_cpu();
    uint64_t h = smp_hartid();
    // A parked hart woken by an interrupt that brought no work goes back to waiting without
    // the lock: a wake-up for it clears idle_waiting (and sends an IPI, which ends the wait).
    bool work = !c->idle_waiting;
    for (uint64_t v = 0; v < SMP_MAX_HARTS && !work; v++) {
        work = __atomic_load_n(&runqs[v].nr, __ATOMIC_RELAXED) > 0;
    }
    if (!work) {
        return false;
    }
    spin_lock(&proc_lock);
    static uint64_t next_reap;
    uint64_t now = monotonic_ns();
    if (now >= next_reap) { // Reaping scans every thread: not on every idle wake-up
        next_reap = now + 10000000ULL;
        proc_reap_locked();
    }
    bool found = runqs[h].nr > 0 || steal_locked(h, 1);
    c->idle_waiting = !found;
    if (found) {
        sched_switch_locked(); // May pick nothing yet (still on_cpu elsewhere): then look again
    } else {
        arm_timer_locked(); // The hart that set the deadline may be busy in the kernel
    }
    spin_unlock(&proc_lock);
    proc_free_released(); // What reaping released, freed without the lock
    return found;
}

// Make a process runnable and put it in a hart's queue; that hart switches to it at once if
// it is parked or runs something that should wait.
static void wake_prepare_locked(struct process *p, int reason)
{
    waitq_remove(p);
    timed_remove(p);
    p->wait_chan = 0;
    p->wake_time = 0;
    p->wake_reason = reason;
    p->state = PROC_RUNNABLE;
    if (__builtin_expect(__atomic_load_n(&wq_active_workers, __ATOMIC_RELAXED) != 0, 0)) {
        wq_on_wake_locked(p);
    }
    TRACE(TRACE_WAKE, p->pid, p->tgid, reason);
}

void sched_wake_locked(struct process *p, int reason)
{
    wake_prepare_locked(p, reason);
    if (p->rq_hart == 0 && !on_hart(p)) {
        enqueue_locked(p); // A thread still on its hart goes back in a queue as it switches
    }
}

// Wake the first thread waiting on `chan`, to run next on this hart, which the caller is about to
// give up (it sleeps waiting for an answer, or has just answered). The woken thread goes in this
// hart's queue, no other hart is woken, and the next switch here picks it before the others, as
// long as both are ordinary threads and it may run here; otherwise it is woken as usual. This is
// the direct handoff of port calls (docs/ports.md).
int sched_handoff_locked(uint64_t chan)
{
    struct process *cur = proc_current();
    for_each_waiter(q, next, chan) {
        (void)next;
        wake_prepare_locked(q, 0);
        if (q->rq_hart != 0 || on_hart(q)) {
            return 1;
        }
        if (!fair(q) || !fair(cur) || !may_run_here(q)) {
            enqueue_locked(q);
            return 1;
        }
        uint64_t h = smp_hartid();
        place(q, h);
        rq_add(q, h, false);
        smp_cpu()->handoff = q;
        return 2;
    }
    return 0;
}

// sched_yield() with nothing else in this hart's queue changes nothing, so it returns without
// proc_lock: a thread yielding in a tight loop would otherwise hold the lock so often that other
// harts wait on it for seconds (the lock is not fair, and under QEMU the hart that just released
// it nearly always takes it again). Every 64th such yield still goes through the scheduler,
// which may steal a thread from a busier hart.
static uint8_t yield_skips[SMP_MAX_HARTS];

void proc_sched_yield(void)
{
    uint64_t h = smp_hartid();
    if (__atomic_load_n(&runqs[h].nr, __ATOMIC_RELAXED) == 0 && ++yield_skips[h] != 0 &&
        (yield_skips[h] & 63) != 0) {
        return;
    }
    spin_lock(&proc_lock);
    proc_current()->yielded = true;
    sched_switch_locked();
    spin_unlock(&proc_lock);
}

int sched_wakeup_n_locked(uint64_t chan, uint32_t limit)
{
    int n = 0;
    for_each_waiter(q, next, chan) {
        if ((uint32_t)n == limit) break;
        sched_wake_locked(q, 0);
        n++;
    }
    return n;
}

int sched_wakeup_locked(uint64_t chan)
{
    return sched_wakeup_n_locked(chan, PROC_MAX);
}

int sched_sleep_locked(uint64_t chan, uint64_t deadline, bool intr)
{
    struct process *p = proc_current();
    if (p->pid == 0) {
        PANIC("sched_sleep: idle context cannot sleep");
    }
    if (intr && signal_pending_locked(p)) {
        return -EINTR;
    }
    if (deadline != 0 && monotonic_ns() >= deadline) {
        return -ETIMEDOUT;
    }
    waitq_add(p, chan);
    p->wake_time = deadline;
    if (deadline != 0) {
        timed_add(p);
        sched_deadline_locked(deadline);
    }
    p->sleep_intr = intr;
    p->state = PROC_SLEEPING;
    if (__builtin_expect(__atomic_load_n(&wq_active_workers, __ATOMIC_RELAXED) != 0, 0)) {
        wq_on_block_locked(p, chan);
    }
    sched_switch_locked();
    return p->wake_reason;
}

int proc_sleep(const void *chan, struct spinlock *lk, uint64_t deadline, bool intr)
{
    spin_lock(&proc_lock);
    if (lk) {
        spin_unlock(lk);
    }
    int ret = sched_sleep_locked((uint64_t)(uintptr_t)chan, deadline, intr);
    spin_unlock(&proc_lock);
    if (lk) {
        spin_lock(lk);
    }
    return ret;
}

void proc_wakeup(const void *chan)
{
    spin_lock(&proc_lock);
    sched_wakeup_locked((uint64_t)(uintptr_t)chan);
    spin_unlock(&proc_lock);
}

void proc_wakeup_one(const void *chan)
{
    spin_lock(&proc_lock);
    sched_wakeup_n_locked((uint64_t)(uintptr_t)chan, 1);
    spin_unlock(&proc_lock);
}

// A sleeping lock whose holder runs on another hart is usually free again sooner than a sleep and
// a wakeup take: wait for it here while `*owner` holds it (`*held` set) and runs, for at most
// PROC_SPIN_NS. The caller holds none of the lock's own spin locks. Returns whether the lock may
// be free now; false means the caller should sleep.
#define PROC_SPIN_NS 200000UL
bool proc_spin_on_owner(const volatile int *held, struct process *const volatile *owner)
{
    struct process *o = *owner;
    if (!o || o == proc_current() || !*held) {
        return false;
    }
    uint64_t end = monotonic_ns() + PROC_SPIN_NS;
    while (proc_running_now(o)) {
        if (!__atomic_load_n(held, __ATOMIC_ACQUIRE) || __atomic_load_n(owner, __ATOMIC_RELAXED) != o) {
            return true;
        }
        if (monotonic_ns() >= end) {
            break;
        }
        __asm__ __volatile__("" ::: "memory");
    }
    return false;
}

// Whether `p` is the thread some hart runs now. Compares pointers only, so `p` may have exited.
bool proc_running_now(const struct process *p)
{
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        if (__atomic_load_n(&smp_cpu_by_id(h)->current, __ATOMIC_RELAXED) == p) {
            return true;
        }
    }
    return false;
}

// Pollers subscribed to a channel, in the channel's hash bucket
static struct poll_sub *pollq[WAITQ_BUCKETS];

void sched_wakeup_io_locked(const void *chan)
{
    uint64_t key = (uint64_t)(uintptr_t)chan;
    sched_wakeup_locked(key);
    // Before the epoll items: a scan that subscribes an item too late sees the generation move
    __atomic_store_n(&poll_generation, poll_generation + 1, __ATOMIC_RELEASE);
    epoll_wakeup_locked(key); // epoll items watching it become ready
    sched_wakeup_locked((uint64_t)(uintptr_t)&poll_generation);
    for (struct poll_sub *sub = pollq[waitq_hash(key)]; sub; sub = sub->next) {
        if (sub->chan == key) {
            sched_wakeup_locked((uint64_t)(uintptr_t)sub->pt); // It unsubscribes when it runs
        }
    }
}

void poll_register(const void *chan)
{
    struct poll_table *pt = proc_current()->poll_table;
    if (!pt) {
        return;
    }
    pt->calls++;
    uint64_t key = (uint64_t)(uintptr_t)chan;
    for (int i = 0; i < pt->n; i++) {
        if (pt->subs[i].chan == key) {
            return;
        }
    }
    if (pt->n == POLL_TABLE_SUBS) {
        pt->complete = false; // Too many: the global generation wakes it
        return;
    }
    pt->subs[pt->n++].chan = key;
}

void poll_table_begin(struct poll_table *pt)
{
    pt->n = 0;
    pt->calls = 0;
    pt->complete = true;
    proc_current()->poll_table = pt;
}

void poll_table_end(void)
{
    proc_current()->poll_table = NULL;
}

struct poll_table *poll_table_swap(struct poll_table *pt)
{
    struct process *p = proc_current();
    struct poll_table *old = p->poll_table;
    p->poll_table = pt;
    return old;
}

uint32_t poll_table_calls(void)
{
    struct poll_table *pt = proc_current()->poll_table;
    return pt ? pt->calls : 0;
}

void poll_table_check(uint32_t calls)
{
    struct poll_table *pt = proc_current()->poll_table;
    if (pt && pt->calls == calls) {
        pt->complete = false; // A poll operation that does not say what wakes it
    }
}

// Sleep until a channel of `pt` (or, if it is incomplete, any pollable object) changes.
// `generation` was read before the scan, so a change during it is not missed.
int proc_poll_sleep_table(struct poll_table *pt, uint64_t generation, uint64_t deadline)
{
    if (!pt->complete) {
        return proc_poll_sleep(generation, deadline);
    }
    spin_lock(&proc_lock);
    int ret = 0;
    if (poll_generation == generation) {
        for (int i = 0; i < pt->n; i++) {
            struct poll_sub *sub = &pt->subs[i];
            sub->pt = pt;
            sub->bucket = waitq_hash(sub->chan);
            sub->prev = NULL;
            sub->next = pollq[sub->bucket];
            if (sub->next) {
                sub->next->prev = sub;
            }
            pollq[sub->bucket] = sub;
        }
        ret = sched_sleep_locked((uint64_t)(uintptr_t)pt, deadline, true);
        for (int i = 0; i < pt->n; i++) {
            struct poll_sub *sub = &pt->subs[i];
            if (sub->prev) {
                sub->prev->next = sub->next;
            } else {
                pollq[sub->bucket] = sub->next;
            }
            if (sub->next) {
                sub->next->prev = sub->prev;
            }
        }
    }
    spin_unlock(&proc_lock);
    return ret;
}

void proc_wakeup_io(const void *chan)
{
    spin_lock(&proc_lock);
    sched_wakeup_io_locked(chan);
    spin_unlock(&proc_lock);
}

uint64_t proc_poll_generation(void)
{
    return __atomic_load_n(&poll_generation, __ATOMIC_ACQUIRE);
}

// Sleep until any pollable object changes. `generation` must have been read before the
// caller checked its descriptors, so that a change in between is not missed.
int proc_poll_sleep(uint64_t generation, uint64_t deadline)
{
    spin_lock(&proc_lock);
    int ret = 0;
    if (poll_generation == generation) {
        ret = sched_sleep_locked((uint64_t)(uintptr_t)&poll_generation, deadline, true);
    }
    spin_unlock(&proc_lock);
    return ret;
}

static int count_running_locked(int *total)
{
    int running = 0;
    *total = 0;
    for_each_proc(q) {
        enum proc_state st = q->state;
        *total += st != PROC_UNUSED && st != PROC_EXITED && st != PROC_ZOMBIE_THREAD;
        running += st == PROC_RUNNING || st == PROC_RUNNABLE;
    }
    return running;
}

void sched_get_info(struct sched_info *info)
{
    spin_lock(&proc_lock);
    memcpy(info->load, load_average, sizeof(load_average));
    info->context_switches = context_switches;
    info->last_pid = proc_last_pid;
    info->forks = (uint64_t)proc_last_pid;
    info->running = count_running_locked(&info->total);
    spin_unlock(&proc_lock);
}

// Exponentially decaying averages of the number of runnable threads, sampled every 5 s.
static void update_load_locked(uint64_t now)
{
    static const uint64_t decay[3] = {60281, 64453, 65173}; // exp(-5 s / period) * LOAD_SCALE
    if (now < next_load_tick) {
        return;
    }
    __atomic_store_n(&next_load_tick, now + 500, __ATOMIC_RELAXED);
    int total;
    uint64_t running = (uint64_t)count_running_locked(&total) * LOAD_SCALE;
    for (int i = 0; i < 3; i++) {
        load_average[i] = (load_average[i] * decay[i] + running * (LOAD_SCALE - decay[i])) / LOAD_SCALE;
    }
}

// Whether `cur`, running on hart `h`, should give way to a waiting thread of the other class
// under real-time throttling: a real-time thread over its share to a waiting ordinary thread,
// and an ordinary thread to a waiting real-time one when a new second starts.
static bool throttle_switch(const struct process *cur, uint64_t h)
{
    int all = __atomic_load_n(&runqs[h].nr, __ATOMIC_RELAXED);
    int rt = __atomic_load_n(&runqs[h].nr_rt, __ATOMIC_RELAXED);
    bool throttled = rt_throttled(h);
    return (!fair(cur) && throttled && all > rt) || (fair(cur) && rt > 0 && !throttled);
}

static void tick_rearm(struct cpu *c)
{
    if (arch_time() >= c->next_tick) {
        // The boot hart services network/GPU housekeeping. Idle secondary
        // harts can coalesce up to ten ticks. Deadlines and IPIs still win.
        bool parked = c->current == c->idle && smp_hartid() != smp_boot_hartid();
        c->next_tick = arch_time() + ARCH_TICK_INTERVAL * (parked ? 10 : 1);
    }
    c->timer_at = NO_DEADLINE;
    arm_timer_locked();
}

// Most ticks only charge the running thread and look whether it should give way. They do it
// without proc_lock when no sleeper or timer is due, no load sample is, and no queue is two
// longer than this hart's (which the tick evens out under the lock). What they touch is this
// hart's own: its current thread's run time (charged only here and in its switches), its
// throttling window, its timer. Returns false when the tick needs the lock.
static bool tick_without_lock(struct cpu *c, uint64_t h)
{
    if (monotonic_ns() >= __atomic_load_n(&next_deadline, __ATOMIC_RELAXED) ||
        timer_ticks() >= __atomic_load_n(&next_load_tick, __ATOMIC_RELAXED)) {
        return false;
    }
    int mine = __atomic_load_n(&runqs[h].nr, __ATOMIC_RELAXED);
    for (uint64_t v = 0; v < SMP_MAX_HARTS; v++) {
        if (v != h && __atomic_load_n(&runqs[v].nr, __ATOMIC_RELAXED) >= mine + 2) {
            return false;
        }
    }
    if (protect_until[h] && arch_time() >= protect_until[h]) {
        protect_until[h] = 0;
        c->resched = true; // Look at the preemption put off when returning to user mode
    }
    if (c->current != c->idle) {
        update_curr(c->current);
        if (throttle_switch(c->current, h)) {
            c->resched = true;
        }
    }
    tick_rearm(c);
    return true;
}

// Handle a timer interrupt: a scheduler tick, a deadline, or both.
void proc_tick(void)
{
    if (tick_without_lock(smp_cpu(), smp_hartid())) {
        return;
    }
    spin_lock(&proc_lock);
    update_load_locked(timer_ticks());
    uint64_t next = timers_run_locked();
    uint64_t now = monotonic_ns();
    for (struct process *p = timed_head, *after; p; p = after) {
        after = p->tm_next; // Waking `p` takes it out of the list
        if (p->state != PROC_SLEEPING || p->wake_time == 0) {
            continue;
        }
        if (now >= p->wake_time) {
            sched_wake_locked(p, -ETIMEDOUT);
        } else {
            if (p->wake_time < next) {
                next = p->wake_time;
            }
            break; // The rest wake later
        }
    }
    __atomic_store_n(&next_deadline, next, __ATOMIC_RELAXED);
    struct cpu *c = smp_cpu();
    uint64_t h = smp_hartid();
    if (protect_until[h] && arch_time() >= protect_until[h]) {
        protect_until[h] = 0;
        c->resched = true; // Look at the preemption put off when returning to user mode
    }
    if (c->current != c->idle) {
        update_curr(c->current);
        steal_locked(h, 2); // Even out the queues: take one from a queue two longer than ours
        if (throttle_switch(c->current, h)) {
            c->resched = true;
        }
    }
    tick_rearm(c);
    spin_unlock(&proc_lock);
}

// ===== Scheduling policy and affinity =====

static uint64_t online_mask(void)
{
    int n = smp_online_count();
    n = n <= 0 ? 1 : n;
    return n >= 64 ? ~0UL : (1UL << n) - 1;
}

// The thread `tid` (0: the caller) if the caller may change it, with proc_lock held.
static struct process *sched_target_locked(int tid, bool change, long *err)
{
    struct process *p = tid == 0 ? proc_current() : tid > 0 ? proc_find_task_locked(tid) : NULL;
    *err = tid < 0 ? -EINVAL : !p ? -ESRCH : 0;
    if (p && change) {
        const struct proc_group *me = proc_current()->group;
        if (me->euid != 0 && me->euid != p->group->uid && me->euid != p->group->euid) {
            *err = -EPERM;
        }
    }
    return *err == 0 ? p : NULL;
}

long proc_sched_setaffinity(int tid, uint64_t mask)
{
    mask &= online_mask();
    if (mask == 0) {
        return -EINVAL;
    }
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, true, &err);
    if (p) {
        p->cpu_mask = mask == online_mask() ? 0 : mask;
        if (p->rq_hart && !may_run_on(p, (uint64_t)p->rq_hart - 1)) {
            save_lag(p, (uint64_t)p->rq_hart - 1);
            rq_remove(p);
            enqueue_locked(p);
        } else if (p != proc_current() && on_hart(p) && !may_run_on(p, (uint64_t)p->last_hart - 1)) {
            struct cpu *c = smp_cpu_by_id((uint64_t)p->last_hart - 1);
            c->resched = true; // It moves when that hart switches
            smp_send_ipi(1UL << (p->last_hart - 1));
        }
    }
    bool move = p && p == proc_current() && !may_run_here(p);
    if (move) {
        sched_switch_locked(); // Continue on an allowed hart
    }
    spin_unlock(&proc_lock);
    return err;
}

long proc_sched_getaffinity(int tid, uint64_t *mask)
{
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, false, &err);
    if (p) {
        *mask = p->cpu_mask ? p->cpu_mask & online_mask() : online_mask();
    }
    spin_unlock(&proc_lock);
    return err;
}

static void update_rt_priority_locked(struct process *p);

// sched_setscheduler() with `policy` >= 0, sched_setparam() with policy -1
long proc_sched_set(int tid, int policy, int priority)
{
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, true, &err);
    if (p) {
        int pol = policy < 0 ? p->policy : policy & ~0x40000000; // SCHED_RESET_ON_FORK
        bool rt = pol == SCHED_FIFO || pol == SCHED_RR;
        if (pol != SCHED_OTHER && pol != SCHED_BATCH && pol != SCHED_IDLE && !rt) {
            err = -EINVAL;
        } else if (rt ? priority < 1 || priority > 99 : priority != 0) {
            err = -EINVAL;
        } else if (proc_current()->group->euid != 0 && (rt || p->rt_priority > 0)) {
            err = -EPERM; // Real-time scheduling, or leaving it, is for root
        } else {
            p->policy = pol;
            p->rt_base = rt ? priority : 0;
            update_rt_priority_locked(p);
        }
    }
    spin_unlock(&proc_lock);
    if (err == 0) {
        proc_yield(); // Let a thread that now goes first run
    }
    return err;
}

long proc_sched_get(int tid, int *policy, int *priority)
{
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, false, &err);
    if (p) {
        *policy = p->policy;
        *priority = p->rt_base; // Not what it inherited
    }
    spin_unlock(&proc_lock);
    return err;
}

void mutex_lock(struct mutex *m)
{
    spin_lock(&m->lk);
    while (m->held) {
        proc_sleep(m, &m->lk, 0, false);
    }
    m->held = true;
    spin_unlock(&m->lk);
}

bool mutex_trylock(struct mutex *m)
{
    spin_lock(&m->lk);
    bool ok = !m->held;
    m->held = true;
    spin_unlock(&m->lk);
    return ok;
}

void mutex_unlock(struct mutex *m)
{
    spin_lock(&m->lk);
    m->held = false;
    proc_wakeup(m);
    spin_unlock(&m->lk);
}

// ===== Futexes =====

long proc_futex_wait(vaddr_t uaddr, uint32_t expected, uint64_t deadline)
{
    struct process *p = proc_current();
    for (;;) {
        // This also makes the page resident, which copy_from_user() needs under the lock.
        uint64_t key = 0;
        if (!mm_futex_key(p->group->mm, uaddr, &key)) {
            return -EFAULT;
        }
        spin_lock(&proc_lock);
        uint32_t actual = 0;
        bool resident = copy_from_user(p->root_pt, &actual, uaddr, sizeof(actual));
        long ret = !resident || actual != expected ? -EAGAIN : sched_sleep_locked(key, deadline, true);
        spin_unlock(&proc_lock);
        if (resident) {
            return ret;
        }
    }
}

// The waiter on `key` that a wake-up of one thread goes to: the highest real-time priority, and
// the longest waiting among equals, as Linux does. Waiters of other policies count as priority 0.
static struct process *best_waiter_locked(uint64_t key)
{
    struct process *best = NULL;
    int best_prio = -1;
    for_each_waiter(q, next, key) {
        int prio = (q->policy == SCHED_FIFO || q->policy == SCHED_RR) ? q->rt_priority : 0;
        if (prio > best_prio) {
            best = q;
            best_prio = prio;
        }
    }
    return best;
}

long proc_futex_requeue(vaddr_t uaddr, vaddr_t uaddr2, int max_wake, int max_requeue)
{
    struct mm *mm = proc_current()->group->mm;
    uint64_t key = 0;
    uint64_t key2 = 0;
    if (!mm_futex_key(mm, uaddr, &key) || (max_requeue > 0 && !mm_futex_key(mm, uaddr2, &key2))) {
        return -EFAULT;
    }
    long woken = 0;
    long moved = 0;
    spin_lock(&proc_lock);
    // A few wake-ups go by priority. Waking everyone leaves the order to the scheduler.
    if (max_wake <= 8) {
        for (struct process *p; woken < max_wake && (p = best_waiter_locked(key)) != NULL; woken++) {
            sched_wake_locked(p, 0);
        }
    }
    for_each_waiter(p, next, key) {
        if (woken < max_wake) {
            sched_wake_locked(p, 0);
            woken++;
        } else if (moved < max_requeue) {
            waitq_remove(p);
            waitq_add(p, key2); // At the back of key2's queue
            moved++;
        } else {
            break;
        }
    }
    spin_unlock(&proc_lock);
    return woken + moved;
}

long proc_futex_wake(vaddr_t uaddr, int max_wake)
{
    return proc_futex_requeue(uaddr, 0, max_wake, 0);
}

static bool futex_has_waiters_locked(uint64_t key)
{
    for_each_waiter(q, next, key) {
        (void)next;
        return true;
    }
    return false;
}

// The effective real-time priority changed (sched_setscheduler(), or priority inheritance):
// requeue `p` if it changed between ordinary and real-time, and let its hart preempt for it.
static void set_rt_priority_locked(struct process *p, int prio)
{
    if (p->rt_priority == prio) {
        return;
    }
    bool was_fair = fair(p);
    int qh1 = p->rq_hart; // Hart + 1 of its queue, 0 if in none
    if (qh1 && was_fair != (prio == 0)) {
        rq_remove(p); // The queue counts its threads by class (nr_rt)
    }
    p->rt_priority = prio;
    if (was_fair != fair(p)) {
        p->placed = false; // Its vruntime is stale: place it afresh as an ordinary thread
    }
    if (qh1) {
        uint64_t qh = (uint64_t)qh1 - 1;
        if (!p->placed) {
            if (p->rq_hart) {
                rq_remove(p);
            }
            place(p, qh);
            rq_add(p, qh, false);
        }
        kick_locked(p, qh);
    }
}

static void update_rt_priority_locked(struct process *p)
{
    set_rt_priority_locked(p, p->rt_base > p->pi_boost ? p->rt_base : p->pi_boost);
}

// Priority inheritance, one level: the owner of a PI futex runs at least at the priority of
// the most important thread waiting for it, until it unlocks one.
static void pi_boost_owner_locked(uint32_t owner_tid, int prio)
{
    if (prio <= 0) {
        return;
    }
    for_each_proc(o) {
        if (o->pid == (int)owner_tid && o->state != PROC_UNUSED && o->state != PROC_EXITED &&
            o->state != PROC_ZOMBIE_THREAD) {
            if (o->pi_boost < prio) {
                o->pi_boost = prio;
                update_rt_priority_locked(o);
            }
            return;
        }
    }
}

// The QoS side of the same: a waiter lends the owner its effective class while it waits, so a
// user-interactive thread waiting for a lock held by a background one does not wait at the
// background band's share of the hart
static void pi_lend_qos_locked(struct process *waiter, uint32_t owner_tid)
{
    int qos = waiter->qos_eff;
    struct process *o = proc_find_task_locked((int)owner_tid);
    if (!o || o == waiter || qos <= o->qos_eff) {
        return;
    }
    sched_qos_override_add_locked(o, qos);
    waiter->pi_qos_owner = o;
    waiter->pi_qos_tid = o->pid;
    waiter->pi_qos = (uint8_t)qos;
}

static void pi_return_qos_locked(struct process *waiter)
{
    if (waiter->pi_qos == 0) {
        return;
    }
    struct process *o = proc_find_task_locked(waiter->pi_qos_tid);
    if (o == waiter->pi_qos_owner) { // Unless it exited (its overrides went with it)
        sched_qos_override_remove_locked(o, waiter->pi_qos);
    }
    waiter->pi_qos = 0;
    waiter->pi_qos_owner = NULL;
}

// The futex word is changed only by compare-and-exchange: user space takes and releases an
// uncontended PI lock with its own CAS at any moment, so a read-modify-write would lose its
// update (the lock then looks owned by a thread that released it, and everyone sleeps).
long proc_futex_lock_pi(vaddr_t uaddr, uint64_t deadline, bool trylock)
{
    struct process *p = proc_current();
    for (;;) {
        uint64_t key = 0;
        if (!mm_futex_key(p->group->mm, uaddr, &key)) {
            return -EFAULT;
        }
        spin_lock(&proc_lock);
        uint32_t val = 0;
        int err = copy_from_user(p->root_pt, &val, uaddr, sizeof(val)) ? -EAGAIN : -EFAULT;
        while (err == -EAGAIN) {
            uint32_t owner = val & FUTEX_TID_MASK;
            if (owner == (uint32_t)p->pid) {
                spin_unlock(&proc_lock);
                return -EDEADLK;
            }
            if (owner == 0) {
                uint32_t nval = (uint32_t)p->pid | (val & FUTEX_OWNER_DIED);
                if (futex_has_waiters_locked(key)) {
                    nval |= FUTEX_WAITERS;
                }
                err = user_cmpxchg_u32(p->root_pt, uaddr, &val, nval);
                if (err == 0) {
                    for_each_waiter(q, next, key) { // They now wait for this thread
                        (void)next;
                        if (q->pi_qos == 0) {
                            pi_lend_qos_locked(q, (uint32_t)p->pid);
                        }
                    }
                    spin_unlock(&proc_lock);
                    return 0;
                }
                continue; // Changed under us (-EAGAIN: look again), or not writable
            }
            if (trylock) {
                spin_unlock(&proc_lock);
                return -EAGAIN;
            }
            if (!(val & FUTEX_WAITERS)) {
                err = user_cmpxchg_u32(p->root_pt, uaddr, &val, val | FUTEX_WAITERS);
                if (err != 0) {
                    continue;
                }
            }
            pi_boost_owner_locked(owner, p->rt_priority);
            pi_lend_qos_locked(p, owner);
            // The owner clears the word in unlock_pi(), under proc_lock, and wakes one waiter.
            long ret = sched_sleep_locked(key, deadline, true);
            pi_return_qos_locked(p);
            spin_unlock(&proc_lock);
            if (ret != 0) {
                return ret;
            }
            err = 1; // Woken: start over
        }
        if (err == 1) {
            continue;
        }
        spin_unlock(&proc_lock);
        if (err == -EINVAL || !user_fault_in_writable(uaddr)) {
            return err == -EINVAL ? -EINVAL : -EFAULT; // Unaligned, or a read-only page
        }
    }
}

long proc_futex_unlock_pi(vaddr_t uaddr)
{
    struct process *p = proc_current();
    for (;;) {
        uint64_t key = 0;
        if (!mm_futex_key(p->group->mm, uaddr, &key)) {
            return -EFAULT;
        }
        spin_lock(&proc_lock);
        uint32_t val = 0;
        int err = copy_from_user(p->root_pt, &val, uaddr, sizeof(val)) ? -EAGAIN : -EFAULT;
        while (err == -EAGAIN) {
            if ((val & FUTEX_TID_MASK) != (uint32_t)p->pid) {
                spin_unlock(&proc_lock);
                return -EPERM;
            }
            err = user_cmpxchg_u32(p->root_pt, uaddr, &val, 0);
        }
        if (err == 0) {
            for_each_waiter(q, next, key) { // No longer this thread's to wait for
                (void)next;
                if (q->pi_qos_owner == p) {
                    pi_return_qos_locked(q);
                }
            }
            for_each_waiter(q, next, key) {
                (void)next;
                sched_wake_locked(q, 0);
                break;
            }
            bool unboosted = p->pi_boost > 0;
            p->pi_boost = 0; // Waiters on other PI locks it holds boost it again when they sleep
            update_rt_priority_locked(p);
            spin_unlock(&proc_lock);
            if (unboosted) {
                proc_yield(); // A more important thread may be waiting for this hart
            }
            return 0;
        }
        spin_unlock(&proc_lock);
        if (err == -EINVAL || !user_fault_in_writable(uaddr)) {
            return err == -EINVAL ? -EINVAL : -EFAULT;
        }
    }
}

// ===== QoS classes and nice values (Phase 27 decision 2, docs/qos.md) =====

const char *qos_name(int qos)
{
    static const char *const names[QOS_CLASSES] = {
        "unspecified", "background", "utility", "default", "user-initiated", "user-interactive",
    };
    return qos >= 0 && qos < QOS_CLASSES ? names[qos] : "?";
}

// `p`'s band changes: its vruntime belongs to the old band, so it leaves the old band's
// average the way a thread leaving the hart does and joins the new one with the lag it kept.
static void change_band_locked(struct process *p, int qos_eff)
{
    if (!fair(p) || !p->placed) {
        p->qos_eff = (uint8_t)qos_eff; // Placed in its band when it next joins a queue
        return;
    }
    if (p->rq_hart) {
        uint64_t h = (uint64_t)p->rq_hart - 1;
        save_lag(p, h);
        rq_remove(p);
        p->qos_eff = (uint8_t)qos_eff;
        place(p, h);
        rq_add(p, h, false);
        kick_locked(p, h);
    } else if (on_hart(p)) {
        uint64_t h = (uint64_t)p->last_hart - 1;
        save_lag(p, h);
        p->qos_eff = (uint8_t)qos_eff;
        place(p, h);
        struct cpu *c = smp_cpu_by_id(h);
        c->resched = true; // Let the hart pick again, by the new band
        if (h != smp_hartid()) {
            smp_send_ipi(1UL << h);
        }
    } else {
        p->qos_eff = (uint8_t)qos_eff; // Asleep: placed in the new band with its lag on waking
    }
}

static void update_qos_locked(struct process *p)
{
    int eff = p->qos;
    for (int q = QOS_CLASSES - 1; q > eff; q--) {
        if (p->qos_override[q]) {
            eff = q;
            break;
        }
    }
    eff = eff == QOS_UNSPECIFIED ? QOS_DEFAULT : eff;
    if (eff > QOS_BACKGROUND && p->group && p->group->pressure_frozen) {
        proc_pressure_thaw_locked(p->group); // Someone waits for it, or it came forward
    }
    int old = p->qos_eff == QOS_UNSPECIFIED ? QOS_DEFAULT : p->qos_eff;
    if (eff == old) {
        p->qos_eff = (uint8_t)eff;
    } else {
        change_band_locked(p, eff);
    }
}

void sched_set_qos_locked(struct process *p, int qos)
{
    if (qos < 0 || qos >= QOS_CLASSES) {
        return;
    }
    p->qos = (uint8_t)qos;
    update_qos_locked(p);
}

int sched_qos_effective(const struct process *p)
{
    int eff = __atomic_load_n(&p->qos_eff, __ATOMIC_RELAXED);
    return eff == QOS_UNSPECIFIED ? QOS_DEFAULT : eff;
}

void sched_qos_override_add_locked(struct process *p, int qos)
{
    if (qos <= QOS_UNSPECIFIED || qos >= QOS_CLASSES || p->qos_override[qos] == 0xffff) {
        return;
    }
    p->qos_override[qos]++;
    update_qos_locked(p);
}

void sched_qos_override_remove_locked(struct process *p, int qos)
{
    if (qos <= QOS_UNSPECIFIED || qos >= QOS_CLASSES || p->qos_override[qos] == 0) {
        return;
    }
    p->qos_override[qos]--;
    update_qos_locked(p);
}

void sched_qos_override_add(struct process *p, int qos)
{
    spin_lock(&proc_lock);
    sched_qos_override_add_locked(p, qos);
    spin_unlock(&proc_lock);
}

void sched_qos_override_remove(struct process *p, int qos)
{
    spin_lock(&proc_lock);
    sched_qos_override_remove_locked(p, qos);
    spin_unlock(&proc_lock);
}

// A new weight applies to the vruntime it gains from now on; its place in the band's average
// moves with the weight, which the next pick takes into account.
void sched_set_nice_locked(struct process *p, int nice)
{
    p->nice = (int8_t)(nice < -20 ? -20 : nice > 19 ? 19 : nice);
}

long proc_qos_set(int tid, int qos)
{
    if (qos < 0 || qos >= QOS_CLASSES) {
        return -EINVAL;
    }
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, true, &err);
    if (p) {
        sched_set_qos_locked(p, qos);
    }
    spin_unlock(&proc_lock);
    return err;
}

long proc_qos_get(int tid, int which)
{
    if (which != QOS_GET_REQUESTED && which != QOS_GET_EFFECTIVE) {
        return -EINVAL;
    }
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, false, &err);
    if (p) {
        err = which == QOS_GET_REQUESTED ? p->qos : sched_qos_effective(p);
    }
    spin_unlock(&proc_lock);
    return err;
}

// sched_setattr(): the policy (unless SCHED_FLAG_KEEP_POLICY) and, unless
// SCHED_FLAG_KEEP_PARAMS, the real-time priority or, for the ordinary policies, the nice value.
long proc_sched_setattr(int tid, uint32_t policy, uint64_t flags, int nice, uint32_t priority)
{
    const uint64_t known = SCHED_FLAG_RESET_ON_FORK | SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_KEEP_PARAMS;
    if (flags & (SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX)) {
        return -EOPNOTSUPP;
    }
    if (flags & ~known) {
        return -EINVAL;
    }
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, true, &err);
    if (!p) {
        spin_unlock(&proc_lock);
        return err;
    }
    int pol = flags & SCHED_FLAG_KEEP_POLICY ? p->policy : (int)policy;
    bool rt = pol == SCHED_FIFO || pol == SCHED_RR;
    bool keep = flags & SCHED_FLAG_KEEP_PARAMS;
    int prio = keep ? p->rt_base : (int)priority;
    bool root = proc_current()->group->euid == 0;
    if (pol != SCHED_OTHER && pol != SCHED_BATCH && pol != SCHED_IDLE && !rt) {
        err = -EINVAL; // SCHED_DEADLINE is not supported
    } else if (rt ? prio < 1 || prio > 99 : prio != 0) {
        err = -EINVAL;
    } else if (!root && (rt || p->rt_priority > 0)) {
        err = -EPERM;
    } else if (!rt && !keep && !root && nice < p->nice) {
        err = -EPERM; // Lowering the nice value is for root (Linux: CAP_SYS_NICE)
    } else {
        p->policy = pol;
        p->rt_base = rt ? prio : 0;
        update_rt_priority_locked(p);
        if (!rt && !keep) {
            sched_set_nice_locked(p, nice);
        }
    }
    spin_unlock(&proc_lock);
    if (err == 0) {
        proc_yield();
    }
    return err;
}

long proc_sched_getattr(int tid, uint32_t *policy, int *nice, uint32_t *priority)
{
    long err;
    spin_lock(&proc_lock);
    struct process *p = sched_target_locked(tid, false, &err);
    if (p) {
        *policy = (uint32_t)p->policy;
        *nice = p->nice;
        *priority = (uint32_t)p->rt_base;
    }
    spin_unlock(&proc_lock);
    return err;
}
