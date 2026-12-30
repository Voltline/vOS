// FILE: kernel/proc/timer.c
// Clocks, sleeping, and timers: a list of armed kernel timers driven by the timer interrupt, and
// the interval timers and POSIX timers built on it

#include "proc_internal.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"

#define NSEC_PER_SEC     1000000000UL
#define TIMERS_MAX       256       // POSIX timers per process
#define TIMER_MIN_PERIOD 100000UL  // Periodic timers interrupt at most this often (ns)
#define OVERRUN_MAX      0x7fffffffUL

// ===== Clocks =====

// CPU-time clock IDs (Linux): ~pid << 3, a flag for threads, and what to measure
#define CPUCLOCK_PROF   0 // User and system time
#define CPUCLOCK_VIRT   1 // User time
#define CPUCLOCK_SCHED  2 // The same as PROF here
#define CPUCLOCK_THREAD 4
#define CPUCLOCK(pid, kind) ((int)(~(unsigned)(pid) << 3 | (kind)))

static uint64_t realtime_offset; // Wall-clock time at boot, in nanoseconds

uint64_t monotonic_ns(void)
{
    return arch_ticks_to_ns(arch_time());
}

static uint64_t realtime_base(void)
{
    uint64_t off = __atomic_load_n(&realtime_offset, __ATOMIC_ACQUIRE);
    if (off == 0) {
        uint64_t expected = 0;
        uint64_t init = arch_rtc_ns() - monotonic_ns();
        if (__atomic_compare_exchange_n(&realtime_offset, &expected, init, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return init;
        }
        return expected;
    }
    return off;
}

uint64_t realtime_ns(void)
{
    return realtime_base() + monotonic_ns();
}

// Whether CPU time of `p` advances `clock`.
static bool clock_counts(int clock, const struct process *p)
{
    int id = ~(clock >> 3);
    return (clock & CPUCLOCK_THREAD) ? p->pid == id : p->tgid == id;
}

// Time that harts running threads that `clock` counts have not accounted yet, and how many such
// harts there are. The current hart has accounted its time.
static uint64_t running_slices(int clock, int *running)
{
    uint64_t sum = 0;
    uint64_t now = arch_time();
    struct cpu *self = smp_cpu();
    *running = 0;
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        struct cpu *c = smp_cpu_by_id(h);
        struct process *q = c->current;
        if (!c->online || !q || q == c->idle || !clock_counts(clock, q)) {
            continue;
        }
        (*running)++;
        uint64_t mark = __atomic_load_n(&c->time_mark, __ATOMIC_RELAXED);
        if (c != self && now > mark && ((clock & 3) != CPUCLOCK_VIRT || c->in_user)) {
            sum += now - mark;
        }
    }
    return sum;
}

// Read a CPU-time clock. Fails if its process or thread no longer exists.
static bool cpu_clock_locked(int clock, uint64_t *ns)
{
    int id = ~(clock >> 3);
    struct process *cur = proc_current();
    for_each_proc(p) {
        bool thread = (clock & CPUCLOCK_THREAD) != 0;
        if (p->state == PROC_UNUSED || (thread ? p->pid != id : p->is_thread || p->tgid != id)) {
            continue;
        }
        if (p == cur || p->group == cur->group) {
            proc_account(TIME_SYS); // Include the current system call
        }
        bool user_only = (clock & 3) == CPUCLOCK_VIRT;
        uint64_t user = thread ? p->utime : p->group->utime;
        uint64_t sys = thread ? p->stime : p->group->stime;
        int running;
        uint64_t slices = running_slices(clock, &running);
        *ns = arch_ticks_to_ns((user_only ? user : user + sys) + slices);
        return true;
    }
    return false;
}

static bool clock_read_locked(int clock, uint64_t *ns)
{
    if (clock < 0) {
        return cpu_clock_locked(clock, ns);
    }
    *ns = clock == CLOCK_REALTIME ? realtime_ns() : monotonic_ns();
    return true;
}

// Reduce a clock ID to CLOCK_REALTIME, CLOCK_MONOTONIC, or a CPU-time clock that exists and that
// the caller may use.
static int resolve_clock(int id, int *clock)
{
    struct process *cur = proc_current();
    switch (id) {
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:
    case CLOCK_REALTIME_ALARM:
    case CLOCK_TAI: // No TAI offset is set, as on Linux without NTP
        *clock = CLOCK_REALTIME;
        return 0;
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_MONOTONIC_COARSE:
    case CLOCK_BOOTTIME:
    case CLOCK_BOOTTIME_ALARM:
        *clock = CLOCK_MONOTONIC;
        return 0;
    case CLOCK_PROCESS_CPUTIME_ID:
        *clock = CPUCLOCK(cur->tgid, CPUCLOCK_SCHED);
        return 0;
    case CLOCK_THREAD_CPUTIME_ID:
        *clock = CPUCLOCK(cur->pid, CPUCLOCK_SCHED | CPUCLOCK_THREAD);
        return 0;
    default:
        break;
    }
    if (id >= 0 || (id & 3) == 3) {
        return -EINVAL;
    }
    int pid = ~(id >> 3);
    if (pid == 0) { // The caller itself
        pid = (id & CPUCLOCK_THREAD) ? cur->pid : cur->tgid;
    }
    *clock = CPUCLOCK(pid, id & 7);
    bool found = false;
    spin_lock(&proc_lock);
    for_each_proc(p) {
        found = found || (p->state != PROC_UNUSED && p->pid == pid &&
                ((id & CPUCLOCK_THREAD) ? p->group == cur->group : !p->is_thread));
    }
    spin_unlock(&proc_lock);
    return found ? 0 : -EINVAL;
}

// Clocks that timers support: the coarse and raw clocks are only for reading.
static int resolve_timer_clock(int id, int *clock)
{
    bool readable_only = id == CLOCK_MONOTONIC_RAW || id == CLOCK_REALTIME_COARSE || id == CLOCK_MONOTONIC_COARSE;
    return readable_only ? -EOPNOTSUPP : resolve_clock(id, clock);
}

int read_timespec(vaddr_t va, uint64_t *out_ns)
{
    struct timespec ts;
    if (!copy_from_user(proc_current()->root_pt, &ts, va, sizeof(ts))) {
        return -EFAULT;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || (uint64_t)ts.tv_nsec >= NSEC_PER_SEC) {
        return -EINVAL;
    }
    uint64_t sec = (uint64_t)ts.tv_sec < 0xffffffffUL ? (uint64_t)ts.tv_sec : 0xffffffffUL;
    *out_ns = sec * NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
    return 0;
}

int read_itimerspec(vaddr_t va, uint64_t *value, uint64_t *interval)
{
    int err = read_timespec(va, interval);
    return err != 0 ? err : read_timespec(va + sizeof(struct timespec), value);
}

static long write_timespec(vaddr_t va, uint64_t ns)
{
    struct timespec ts = {(int64_t)(ns / NSEC_PER_SEC), (int64_t)(ns % NSEC_PER_SEC)};
    return copy_to_user(proc_current()->root_pt, va, &ts, sizeof(ts)) ? 0 : -EFAULT;
}

long sys_clock_gettime(int id, vaddr_t tp_va)
{
    int clock;
    uint64_t ns = 0;
    int err = resolve_clock(id, &clock);
    if (err != 0) {
        return err;
    }
    if (clock >= 0) {
        ns = clock == CLOCK_REALTIME ? realtime_ns() : monotonic_ns();
        return write_timespec(tp_va, ns);
    }
    spin_lock(&proc_lock);
    bool ok = clock_read_locked(clock, &ns);
    spin_unlock(&proc_lock);
    return ok ? write_timespec(tp_va, ns) : -EINVAL;
}

long sys_clock_settime(int id, vaddr_t tp_va)
{
    uint64_t ns = 0;
    int err = read_timespec(tp_va, &ns);
    if (err != 0) {
        return err;
    }
    if (id != CLOCK_REALTIME) {
        return -EINVAL;
    }
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    spin_lock(&proc_lock);
    __atomic_store_n(&realtime_offset, ns - monotonic_ns(), __ATOMIC_RELEASE);
    // Absolute timers and sleeps follow the clock: recompute their deadlines.
    sched_wakeup_locked((uint64_t)(uintptr_t)&realtime_offset);
    for_each_proc(p) {
        if (p->state == PROC_SLEEPING && p->wake_realtime != 0 && p->wake_time != 0) {
            p->wake_time = clock_deadline(CLOCK_REALTIME, p->wake_realtime);
            sched_retime_locked(p);
        }
    }
    timerfd_clock_was_set_locked();
    sched_deadline_locked(1);
    spin_unlock(&proc_lock);
    return 0;
}

long sys_clock_getres(int id, vaddr_t res_va)
{
    int clock;
    int err = resolve_clock(id, &clock);
    return err != 0 || res_va == 0 ? err : write_timespec(res_va, arch_ticks_to_ns(1) ? arch_ticks_to_ns(1) : 1);
}

// ===== Sleeping =====

uint64_t clock_deadline(int clock, uint64_t ns)
{
    uint64_t base = clock == CLOCK_REALTIME ? realtime_base() : 0;
    return ns > base ? ns - base : 1;
}

// A restarted system call keeps its original deadline, so stopping and continuing a process does
// not extend its sleep.
uint64_t deadline_after(uint64_t ns)
{
    struct process *p = proc_current();
    if (!p->restarting) {
        p->restart_deadline = monotonic_ns() + ns;
    }
    return p->restart_deadline;
}

static uint64_t cpu_deadline(int clock, uint64_t target);

// Sleep until a CPU-time clock reaches a time, looking again whenever it could have.
static long cpu_nanosleep(int clock, bool absolute, uint64_t ns, vaddr_t rem_va)
{
    struct process *p = proc_current();
    uint64_t now = 0;
    int why = 0;
    spin_lock(&proc_lock);
    bool exists = cpu_clock_locked(clock, &now);
    uint64_t target = absolute ? ns : now + ns;
    while (exists && now < target && why != -EINTR) {
        uint64_t deadline = cpu_deadline(clock, target);
        // While no thread runs that the clock counts, look again now and then.
        uint64_t later = monotonic_ns() + 10 * NSEC_PER_MSEC;
        why = sched_sleep_locked((uint64_t)(uintptr_t)&p->wake_time, deadline < later ? deadline : later, true);
        exists = cpu_clock_locked(clock, &now);
    }
    spin_unlock(&proc_lock);
    if (!exists) {
        return -EINVAL;
    }
    if (now >= target) {
        return 0;
    }
    if (rem_va != 0 && !absolute && write_timespec(rem_va, target - now) != 0) {
        return -EFAULT;
    }
    return -EINTR;
}

long sys_clock_nanosleep(int id, int flags, vaddr_t req_va, vaddr_t rem_va)
{
    int clock;
    uint64_t ns = 0;
    int err = id == CLOCK_THREAD_CPUTIME_ID ? -EINVAL : resolve_timer_clock(id, &clock);
    if (err == 0) {
        // The CPU time of the caller's own thread cannot advance while it sleeps.
        err = clock < 0 && (clock & CPUCLOCK_THREAD) && ~(clock >> 3) == proc_current()->pid
                  ? -EINVAL
                  : read_timespec(req_va, &ns);
    }
    if (err != 0) {
        return err;
    }
    if (clock < 0) {
        return cpu_nanosleep(clock, (flags & TIMER_ABSTIME) != 0, ns, rem_va);
    }
    if (ns == 0) {
        proc_yield();
        return 0;
    }
    bool absolute = (flags & TIMER_ABSTIME) != 0;
    uint64_t deadline = absolute ? 0 : deadline_after(ns);
    // Setting the clock wakes sleepers on realtime_offset. Nothing else wakes this channel.
    const void *chan = absolute && clock == CLOCK_REALTIME ? (const void *)&realtime_offset
                                                          : &proc_current()->wake_time;
    int why;
    spin_lock(&proc_lock);
    do {
        if (absolute) {
            deadline = clock_deadline(clock, ns);
        }
        why = sched_sleep_locked((uint64_t)(uintptr_t)chan, deadline, true);
    } while (why == 0);
    spin_unlock(&proc_lock);
    if (why == -ETIMEDOUT) {
        return 0;
    }
    if (rem_va != 0 && !absolute) {
        uint64_t now = monotonic_ns();
        if (write_timespec(rem_va, deadline > now ? deadline - now : 0) != 0) {
            return -EFAULT;
        }
    }
    return -ERESTARTNOHAND;
}

// ===== Kernel timers =====

static struct ktimer *armed_timers; // Protected by proc_lock

// When a CPU-time clock can reach `target` at the earliest, in monotonic time: each running
// thread that it counts advances it at most as fast as real time. NO_DEADLINE while none runs;
// the scheduler looks again when one starts.
static uint64_t cpu_deadline(int clock, uint64_t target)
{
    uint64_t now = 0;
    if (!cpu_clock_locked(clock, &now)) {
        return NO_DEADLINE;
    }
    int running;
    running_slices(clock, &running);
    if (now >= target) {
        return monotonic_ns();
    }
    return running == 0 ? NO_DEADLINE : monotonic_ns() + (target - now + running - 1) / running;
}

// When to interrupt for a timer, in monotonic time.
static uint64_t timer_deadline(const struct ktimer *t)
{
    return t->clock < 0 ? cpu_deadline(t->clock, t->expires) : clock_deadline(t->clock, t->expires);
}

void timers_switch_in_locked(struct process *p)
{
    for (struct ktimer *t = armed_timers; t; t = t->next) {
        if (t->clock < 0 && clock_counts(t->clock, p)) {
            sched_deadline_locked(timer_deadline(t));
        }
    }
}

void timer_cancel_locked(struct ktimer *t)
{
    for (struct ktimer **link = &armed_timers; *link; link = &(*link)->next) {
        if (*link == t) {
            *link = t->next;
            break;
        }
    }
    t->expires = 0;
}

void timer_set_locked(struct ktimer *t, int clock, bool absolute, uint64_t value, uint64_t interval)
{
    timer_cancel_locked(t);
    t->interval = interval;
    // Setting the wall clock must not affect relative timers.
    t->clock = !absolute && clock == CLOCK_REALTIME ? CLOCK_MONOTONIC : clock;
    uint64_t now = 0;
    if (value == 0 || !clock_read_locked(t->clock, &now)) {
        return;
    }
    t->expires = absolute ? value : now + value;
    t->next = armed_timers;
    armed_timers = t;
    sched_deadline_locked(timer_deadline(t));
}

struct linux_itimerspec timer_get_locked(const struct ktimer *t)
{
    uint64_t now = 0;
    uint64_t left = 0;
    if (t->expires != 0 && clock_read_locked(t->clock, &now)) {
        left = t->expires > now ? t->expires - now : 1; // Due, but the interrupt is still to come
    }
    return (struct linux_itimerspec){
        (int64_t)(t->interval / NSEC_PER_SEC), (int64_t)(t->interval % NSEC_PER_SEC),
        (int64_t)(left / NSEC_PER_SEC), (int64_t)(left % NSEC_PER_SEC),
    };
}

uint64_t timers_run_locked(void)
{
    uint64_t next = NO_DEADLINE;
    struct ktimer *t;
    for (struct ktimer **link = &armed_timers; (t = *link) != NULL;) {
        uint64_t now = 0;
        bool due = clock_read_locked(t->clock, &now) && now >= t->expires;
        uint64_t count = 1;
        uint64_t earliest = 0;
        if (due && t->interval != 0) {
            count += (now - t->expires) / t->interval;
            t->expires += count * t->interval;
            earliest = monotonic_ns() + TIMER_MIN_PERIOD;
        }
        if (due && t->interval == 0) {
            t->expires = 0;
            *link = t->next;
        } else {
            uint64_t deadline = timer_deadline(t);
            deadline = deadline > earliest ? deadline : earliest;
            next = deadline < next ? deadline : next;
            link = &t->next;
        }
        if (due) {
            t->fire(t, count);
        }
    }
    return next;
}

// ===== Interval timers =====

static const struct {
    int sig;
    int kind; // CPU-time clock, or -1 for real time
} itimers[ITIMER_COUNT] = {{SIGALRM, -1}, {SIGVTALRM, CPUCLOCK_VIRT}, {SIGPROF, CPUCLOCK_PROF}};

static void itimer_fire(struct ktimer *t, uint64_t count)
{
    (void)count;
    struct proc_group *g = (struct proc_group *)t->arg;
    struct ksiginfo info = {.code = SI_KERNEL};
    signal_send_group_locked(g, itimers[t - g->itimers].sig, &info);
}

long sys_itimer(int which, vaddr_t new_va, vaddr_t old_va)
{
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    struct {
        int64_t interval_sec, interval_usec;
        int64_t value_sec, value_usec;
    } tv;
    if (which < 0 || which >= ITIMER_COUNT) {
        return -EINVAL;
    }
    uint64_t value = 0;
    uint64_t interval = 0;
    if (new_va != 0) {
        if (!copy_from_user(p->root_pt, &tv, new_va, sizeof(tv))) {
            return -EFAULT;
        }
        if (tv.interval_sec < 0 || tv.value_sec < 0 || (uint64_t)tv.interval_usec >= 1000000UL ||
            (uint64_t)tv.value_usec >= 1000000UL) {
            return -EINVAL;
        }
        const int64_t max = 0xffffffffL;
        value = (uint64_t)(tv.value_sec < max ? tv.value_sec : max) * NSEC_PER_SEC + (uint64_t)tv.value_usec * 1000;
        interval = (uint64_t)(tv.interval_sec < max ? tv.interval_sec : max) * NSEC_PER_SEC + (uint64_t)tv.interval_usec * 1000;
    }
    struct ktimer *t = &g->itimers[which];
    spin_lock(&proc_lock);
    struct linux_itimerspec old = timer_get_locked(t);
    if (new_va != 0) {
        t->fire = itimer_fire;
        t->arg = g;
        int kind = itimers[which].kind;
        timer_set_locked(t, kind < 0 ? CLOCK_MONOTONIC : CPUCLOCK(g->tgid, kind), false, value, interval);
    }
    spin_unlock(&proc_lock);
    // Round up, so that an armed timer never reads as disarmed.
    uint64_t left = (uint64_t)old.value_sec * 1000000UL + ((uint64_t)old.value_nsec + 999) / 1000;
    tv.interval_sec = old.interval_sec;
    tv.interval_usec = old.interval_nsec / 1000;
    tv.value_sec = (int64_t)(left / 1000000UL);
    tv.value_usec = (int64_t)(left % 1000000UL);
    return old_va == 0 || copy_to_user(p->root_pt, old_va, &tv, sizeof(tv)) ? 0 : -EFAULT;
}

// ===== POSIX timers =====

#define SIGEV_SIGNAL    0
#define SIGEV_NONE      1
#define SIGEV_THREAD_ID 4

struct linux_sigevent {
    uint64_t value;
    int32_t signo;
    int32_t notify;
    int32_t tid;
    int32_t pad[11];
};

struct posix_timer {
    struct ktimer timer;
    struct posix_timer *next; // Timers of the process
    struct proc_group *group;
    int id;
    int clock;   // As given to timer_create()
    int notify;
    int tid;     // SIGEV_THREAD_ID: receiver
    int overrun; // Of the signal delivered last
    struct sigqueued signal; // At most one signal per timer is queued
};

static void posix_timer_fire(struct ktimer *kt, uint64_t count)
{
    struct posix_timer *t = (struct posix_timer *)kt->arg;
    if (t->notify == SIGEV_NONE) {
        return;
    }
    // Expirations while the signal is still queued only count as overruns.
    uint64_t overrun = count - 1;
    if (t->signal.queue) {
        overrun = t->signal.info.uid + count;
    }
    t->signal.info.uid = (uint32_t)(overrun < OVERRUN_MAX ? overrun : OVERRUN_MAX);
    if (!t->signal.queue) {
        signal_send_timer_locked(t->group, t->notify == SIGEV_THREAD_ID ? t->tid : 0, &t->signal);
    }
}

static struct posix_timer *find_timer_locked(int id)
{
    struct posix_timer *t = proc_current()->group->timers;
    while (t && t->id != id) {
        t = t->next;
    }
    return t;
}

static void delete_timer_locked(struct posix_timer **link)
{
    struct posix_timer *t = *link;
    *link = t->next;
    t->group->timer_count--;
    timer_cancel_locked(&t->timer);
    signal_unqueue_locked(&t->signal);
    kfree(t);
}

void timers_release(struct proc_group *g, bool exiting)
{
    spin_lock(&proc_lock);
    while (g->timers) {
        delete_timer_locked(&g->timers);
    }
    for (int i = 0; exiting && i < ITIMER_COUNT; i++) {
        timer_cancel_locked(&g->itimers[i]);
    }
    spin_unlock(&proc_lock);
}

long sys_timer_create(int id, vaddr_t event_va, vaddr_t timer_va)
{
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    int clock;
    int err = resolve_timer_clock(id, &clock);
    if (err != 0) {
        return err;
    }
    struct linux_sigevent ev = {.signo = SIGALRM, .notify = SIGEV_SIGNAL};
    if (event_va != 0 && !copy_from_user(p->root_pt, &ev, event_va, offsetof(struct linux_sigevent, pad))) {
        return -EFAULT;
    }
    if ((ev.notify != SIGEV_SIGNAL && ev.notify != SIGEV_NONE && ev.notify != SIGEV_THREAD_ID) ||
        (ev.notify != SIGEV_NONE && (ev.signo <= 0 || ev.signo >= NSIG))) {
        return -EINVAL;
    }

    struct posix_timer *t = (struct posix_timer *)kzalloc(sizeof(struct posix_timer));
    t->timer.fire = posix_timer_fire;
    t->timer.arg = t;
    t->group = g;
    t->clock = clock;
    t->notify = ev.notify;
    t->tid = ev.tid;
    spin_lock(&proc_lock);
    if (ev.notify == SIGEV_THREAD_ID && !proc_find_thread_locked(g, ev.tid)) {
        err = -EINVAL;
    } else if (g->timer_count >= TIMERS_MAX) {
        err = -EAGAIN;
    } else {
        t->id = g->next_timer_id++;
        t->next = g->timers;
        g->timers = t;
        g->timer_count++;
    }
    int timer = t->id;
    t->signal.sig = ev.signo;
    t->signal.last_overrun = &t->overrun;
    t->signal.info = (struct ksiginfo){
        .code = SI_TIMER, .pid = timer, .value = event_va != 0 ? ev.value : (uint64_t)timer,
    };
    spin_unlock(&proc_lock);
    if (err != 0) {
        kfree(t);
        return err;
    }
    if (!copy_to_user(p->root_pt, timer_va, &timer, sizeof(timer))) {
        sys_timer_delete(timer);
        return -EFAULT;
    }
    return 0;
}

long sys_timer_settime(int timer, int flags, vaddr_t new_va, vaddr_t old_va)
{
    uint64_t value;
    uint64_t interval;
    int err = read_itimerspec(new_va, &value, &interval);
    if (err != 0) {
        return err;
    }
    struct linux_itimerspec old = {0};
    spin_lock(&proc_lock);
    struct posix_timer *t = find_timer_locked(timer);
    if (t) {
        old = timer_get_locked(&t->timer);
        timer_set_locked(&t->timer, t->clock, (flags & TIMER_ABSTIME) != 0, value, interval);
    }
    spin_unlock(&proc_lock);
    if (!t) {
        return -EINVAL;
    }
    return old_va == 0 || copy_to_user(proc_current()->root_pt, old_va, &old, sizeof(old)) ? 0 : -EFAULT;
}

long sys_timer_gettime(int timer, vaddr_t cur_va)
{
    struct linux_itimerspec cur = {0};
    spin_lock(&proc_lock);
    struct posix_timer *t = find_timer_locked(timer);
    if (t) {
        cur = timer_get_locked(&t->timer);
    }
    spin_unlock(&proc_lock);
    if (!t) {
        return -EINVAL;
    }
    return copy_to_user(proc_current()->root_pt, cur_va, &cur, sizeof(cur)) ? 0 : -EFAULT;
}

long sys_timer_getoverrun(int timer)
{
    spin_lock(&proc_lock);
    struct posix_timer *t = find_timer_locked(timer);
    long ret = t ? t->overrun : -EINVAL;
    spin_unlock(&proc_lock);
    return ret;
}

long sys_timer_delete(int timer)
{
    long ret = -EINVAL;
    spin_lock(&proc_lock);
    for (struct posix_timer **link = &proc_current()->group->timers; *link; link = &(*link)->next) {
        if ((*link)->id == timer) {
            delete_timer_locked(link);
            ret = 0;
            break;
        }
    }
    spin_unlock(&proc_lock);
    return ret;
}
