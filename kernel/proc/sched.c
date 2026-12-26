// FILE: kernel/proc/sched.c
// SMP scheduler: context switching, sleep/wakeup, timeouts, FPU state, and sleeping locks

#include "proc_internal.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"
#include "trace.h"

struct spinlock proc_lock = SPINLOCK_INIT("proc");
static uint64_t poll_generation = 0;
static uint64_t load_average[3];
static uint64_t next_load_tick;
static uint64_t context_switches;
static uint64_t next_deadline = NO_DEADLINE; // Earliest deadline of all sleepers and timers


#define SCHED_FIFO 1

static bool may_run_here(const struct process *p)
{
    return p->cpu_mask == 0 || (p->cpu_mask & (1UL << smp_hartid()));
}

static bool candidate(const struct process *p, int prio)
{
    return p->state == PROC_RUNNABLE && p->rt_priority == prio && may_run_here(p);
}

// The next thread for this hart, or NULL to keep `cur` (if it is still running) or idle.
// Real-time threads go first, highest priority first; SCHED_FIFO ones keep the hart until they
// block or something more important arrives, and SCHED_RR ones and everything else take turns
// in list order after `cur`. Idle contexts are not in the list, so they start from the head.
static struct process *pick_next_locked(struct process *cur)
{
    bool listed = cur->kstack != 0;
    bool cur_runs = listed && cur->state == PROC_RUNNING && may_run_here(cur);
    int prio = cur_runs ? cur->rt_priority : 0;
    for (struct process *p = proc_list; p; p = p->next_proc) {
        if (p->state == PROC_RUNNABLE && p->rt_priority > prio && may_run_here(p)) {
            prio = p->rt_priority;
        }
    }
    if (cur_runs && prio > 0 && cur->rt_priority == prio && cur->policy == SCHED_FIFO) {
        return NULL;
    }
    for (struct process *p = listed ? cur->next_proc : proc_list; p; p = p->next_proc) {
        if (candidate(p, prio)) {
            return p;
        }
    }
    for (struct process *p = proc_list; p && listed; p = p->next_proc) {
        if (candidate(p, prio)) {
            return p; // Possibly `cur` itself, woken again before it switched away
        }
        if (p == cur) {
            break;
        }
    }
    return NULL;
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
void sched_switch_locked(void)
{
    struct cpu *c = smp_cpu();
    struct process *prev = c->current;
    struct process *next = pick_next_locked(prev);
    if (!next) {
        if (prev->state == PROC_RUNNING && (prev == c->idle || may_run_here(prev))) {
            return;
        }
        next = c->idle;
    }
    if (c->noff != 1) {
        PANIC("sched_switch: pid %d switched with %d locks held", prev->pid, c->noff);
    }

    if (prev != c->idle && prev != next) {
        if (prev->state == PROC_RUNNING) {
            prev->nivcsw++;
            prev->group->nivcsw++;
        } else {
            prev->nvcsw++;
            prev->group->nvcsw++;
        }
    }
    if (prev->state == PROC_RUNNING) {
        prev->state = PROC_RUNNABLE;
    }
    if (next != prev) {
        bool to_idle = next == c->idle;
        TRACE(TRACE_SWITCH, to_idle ? 0 : next->pid, to_idle ? 0 : next->tgid,
              prev->state == PROC_RUNNABLE ? 0 : prev->state);
    }
    next->state = PROC_RUNNING;
    c->current = next;
    if (next == prev) {
        return;
    }
    c->in_user = false;
    context_switches++;
    proc_account_as(prev, prev == c->idle ? TIME_IDLE : TIME_SYS);
    if (next != c->idle) {
        timers_switch_in_locked(next); // After charging `prev`, whose time `next` must not get
    }

    if (prev != c->idle) {
        arch_fp_save(prev->fp);
        if (prev->vec) {
            arch_vec_save(prev->vec);
        }
    }
    if (next != c->idle) {
        arch_fp_restore(next->fp);
        if (next->vec) {
            arch_vec_restore(next->vec);
        }
    }
    // The interrupt-enable state belongs to the interrupted context, not the hart.
    bool intena = c->intena;
    vmm_switch(next->root_pt);
    arch_switch_context(&prev->ctx, &next->ctx);
    smp_cpu()->intena = intena;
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
    if (at < c->timer_at) {
        c->timer_at = at;
        arch_timer_set(at);
    }
}

void sched_deadline_locked(uint64_t deadline)
{
    if (deadline < next_deadline) {
        next_deadline = deadline;
        arm_timer_locked();
    }
}

bool proc_run_one(void)
{
    spin_lock(&proc_lock);
    proc_reap_locked();
    struct cpu *c = smp_cpu();
    bool found = pick_next_locked(c->idle) != NULL;
    c->idle_waiting = !found;
    if (found) {
        sched_switch_locked();
    } else {
        arm_timer_locked(); // The hart that set the deadline may be busy in the kernel
    }
    spin_unlock(&proc_lock);
    return found;
}

// Make a process runnable and wake a parked hart to run it.
void sched_wake_locked(struct process *p, int reason)
{
    p->wait_chan = 0;
    p->wake_time = 0;
    p->wake_reason = reason;
    p->state = PROC_RUNNABLE;
    TRACE(TRACE_WAKE, p->pid, p->tgid, reason);
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        struct cpu *c = smp_cpu_by_id(h);
        if (c->idle_waiting && (p->cpu_mask == 0 || (p->cpu_mask & (1UL << h)))) {
            c->idle_waiting = false;
            if (h != smp_hartid()) {
                smp_send_ipi(1UL << h);
            }
            return;
        }
    }
    // No hart is idle. A real-time thread takes a hart from a less important one at once,
    // instead of waiting for that hart's next tick: the window server keeps its frame rate
    // while programs keep every hart busy.
    if (p->rt_priority == 0) {
        return;
    }
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        struct cpu *c = smp_cpu_by_id(h);
        struct process *cur = c->current;
        if (!c->online || (p->cpu_mask != 0 && !(p->cpu_mask & (1UL << h))) || !cur ||
            cur->rt_priority >= p->rt_priority) {
            continue;
        }
        c->resched = true;
        if (h != smp_hartid()) {
            smp_send_ipi(1UL << h);
        }
        return;
    }
}

void sched_wakeup_locked(uint64_t chan)
{
    for_each_proc(q) {
        if (q->state == PROC_SLEEPING && q->wait_chan == chan) {
            sched_wake_locked(q, 0);
        }
    }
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
    p->wait_chan = chan;
    p->wake_time = deadline;
    if (deadline != 0) {
        sched_deadline_locked(deadline);
    }
    p->sleep_intr = intr;
    p->state = PROC_SLEEPING;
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

void sched_wakeup_io_locked(const void *chan)
{
    sched_wakeup_locked((uint64_t)(uintptr_t)chan);
    poll_generation++;
    sched_wakeup_locked((uint64_t)(uintptr_t)&poll_generation);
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
    next_load_tick = now + 500;
    int total;
    uint64_t running = (uint64_t)count_running_locked(&total) * LOAD_SCALE;
    for (int i = 0; i < 3; i++) {
        load_average[i] = (load_average[i] * decay[i] + running * (LOAD_SCALE - decay[i])) / LOAD_SCALE;
    }
}

// Handle a timer interrupt: a scheduler tick, a deadline, or both.
void proc_tick(void)
{
    spin_lock(&proc_lock);
    update_load_locked(timer_ticks());
    uint64_t next = timers_run_locked();
    uint64_t now = monotonic_ns();
    for_each_proc(p) {
        if (p->state != PROC_SLEEPING || p->wake_time == 0) {
            continue;
        }
        if (now >= p->wake_time) {
            sched_wake_locked(p, -ETIMEDOUT);
        } else if (p->wake_time < next) {
            next = p->wake_time;
        }
    }
    next_deadline = next;
    struct cpu *c = smp_cpu();
    if (arch_time() >= c->next_tick) {
        c->next_tick = arch_time() + ARCH_TICK_INTERVAL;
    }
    c->timer_at = NO_DEADLINE;
    arm_timer_locked();
    spin_unlock(&proc_lock);
}

// ===== Scheduling policy and affinity =====

#define SCHED_OTHER 0
#define SCHED_RR    2
#define SCHED_BATCH 3
#define SCHED_IDLE  5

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
    }
    bool move = p == proc_current() && !may_run_here(p);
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
            p->policy = rt ? pol : SCHED_OTHER;
            p->rt_priority = rt ? priority : 0;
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
        *priority = p->rt_priority;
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
    for_each_proc(p) {
        if (p->state != PROC_SLEEPING || p->wait_chan != key) {
            continue;
        }
        if (woken < max_wake) {
            sched_wake_locked(p, 0);
            woken++;
        } else if (moved < max_requeue) {
            p->wait_chan = key2;
            moved++;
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
    for_each_proc(q) {
        if (q->state == PROC_SLEEPING && q->wait_chan == key) {
            return true;
        }
    }
    return false;
}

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
        if (!copy_from_user(p->root_pt, &val, uaddr, sizeof(val))) {
            spin_unlock(&proc_lock);
            continue;
        }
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
            bool wrote = copy_to_user(p->root_pt, uaddr, &nval, sizeof(nval));
            spin_unlock(&proc_lock);
            if (!wrote) {
                continue;
            }
            return 0;
        }
        if (trylock) {
            spin_unlock(&proc_lock);
            return -EAGAIN;
        }
        if (!(val & FUTEX_WAITERS)) {
            uint32_t nval = val | FUTEX_WAITERS;
            if (!copy_to_user(p->root_pt, uaddr, &nval, sizeof(nval))) {
                spin_unlock(&proc_lock);
                continue;
            }
        }
        long ret = sched_sleep_locked(key, deadline, true);
        spin_unlock(&proc_lock);
        if (ret != 0) {
            return ret;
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
        if (!copy_from_user(p->root_pt, &val, uaddr, sizeof(val))) {
            spin_unlock(&proc_lock);
            continue;
        }
        if ((val & FUTEX_TID_MASK) != (uint32_t)p->pid) {
            spin_unlock(&proc_lock);
            return -EPERM;
        }
        uint32_t nval = 0;
        if (!copy_to_user(p->root_pt, uaddr, &nval, sizeof(nval))) {
            spin_unlock(&proc_lock);
            continue;
        }
        for_each_proc(q) {
            if (q->state == PROC_SLEEPING && q->wait_chan == key) {
                sched_wake_locked(q, 0);
                break;
            }
        }
        spin_unlock(&proc_lock);
        return 0;
    }
}
