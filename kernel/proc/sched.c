// FILE: kernel/proc/sched.c
// SMP scheduler: context switching, sleep/wakeup, timeouts, FPU state, and sleeping locks

#include "proc_internal.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"

struct spinlock proc_lock = SPINLOCK_INIT("proc");
static uint64_t poll_generation = 0;
static uint64_t load_average[3];
static uint64_t next_load_tick;
static uint64_t context_switches;
static uint64_t next_deadline = NO_DEADLINE; // Earliest deadline of all sleepers and timers

__attribute__((naked))
static void switch_context(struct cpu_context *prev, struct cpu_context *next)
{
    __asm__ __volatile__(
        "sd ra,  0(a0)\n"
        "sd sp,  8(a0)\n"
        "sd s0,  16(a0)\n"
        "sd s1,  24(a0)\n"
        "sd s2,  32(a0)\n"
        "sd s3,  40(a0)\n"
        "sd s4,  48(a0)\n"
        "sd s5,  56(a0)\n"
        "sd s6,  64(a0)\n"
        "sd s7,  72(a0)\n"
        "sd s8,  80(a0)\n"
        "sd s9,  88(a0)\n"
        "sd s10, 96(a0)\n"
        "sd s11, 104(a0)\n"

        "ld ra,  0(a1)\n"
        "ld sp,  8(a1)\n"
        "ld s0,  16(a1)\n"
        "ld s1,  24(a1)\n"
        "ld s2,  32(a1)\n"
        "ld s3,  40(a1)\n"
        "ld s4,  48(a1)\n"
        "ld s5,  56(a1)\n"
        "ld s6,  64(a1)\n"
        "ld s7,  72(a1)\n"
        "ld s8,  80(a1)\n"
        "ld s9,  88(a1)\n"
        "ld s10, 96(a1)\n"
        "ld s11, 104(a1)\n"
        "ret\n"
    );
}

// The kernel itself is built without FP instructions, so user FP registers stay live across
// traps and only need saving when switching processes or building signal frames.
#define FP_ALL(op)                                                                       \
    op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) op(8) op(9) op(10) op(11) op(12)      \
    op(13) op(14) op(15) op(16) op(17) op(18) op(19) op(20) op(21) op(22) op(23) op(24)   \
    op(25) op(26) op(27) op(28) op(29) op(30) op(31)
#define FP_STORE(n) "fsd f" #n ", " #n "*8(a0)\n"
#define FP_LOAD(n)  "fld f" #n ", " #n "*8(a0)\n"

__attribute__((naked))
void fp_save(uint64_t *fp)
{
    __asm__ __volatile__(
        ".option push\n"
        ".option arch, +f, +d\n"
        "li t0, 0x6000\n"
        "csrs sstatus, t0\n"
        FP_ALL(FP_STORE)
        "frcsr t0\n"
        "sd t0, 256(a0)\n"
        "ret\n"
        ".option pop\n"
    );
}

__attribute__((naked))
void fp_restore(const uint64_t *fp)
{
    __asm__ __volatile__(
        ".option push\n"
        ".option arch, +f, +d\n"
        "li t0, 0x6000\n"
        "csrs sstatus, t0\n"
        FP_ALL(FP_LOAD)
        "ld t0, 256(a0)\n"
        "fscsr t0\n"
        "ret\n"
        ".option pop\n"
    );
}

static struct process *pick_next_locked(struct process *cur)
{
    // Round robin: the runnable process after `cur` in the list, wrapping around. Idle contexts
    // are not in the list, so they start from the head.
    bool listed = cur->kstack != 0;
    for (struct process *p = listed ? cur->next_proc : proc_list; p; p = p->next_proc) {
        if (p->state == PROC_RUNNABLE) {
            return p;
        }
    }
    for (struct process *p = proc_list; p && listed; p = p->next_proc) {
        if (p->state == PROC_RUNNABLE) {
            return p;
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
    uint64_t now = read_time();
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
        if (prev->state == PROC_RUNNING) {
            return;
        }
        next = c->idle;
    }
    if (c->noff != 1) {
        PANIC("sched_switch: pid %d switched with %d locks held", prev->pid, c->noff);
    }

    if (prev->state == PROC_RUNNING) {
        prev->state = PROC_RUNNABLE;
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
        fp_save(prev->fp);
    }
    if (next != c->idle) {
        fp_restore(next->fp);
    }
    // The interrupt-enable state belongs to the interrupted context, not the hart.
    bool intena = c->intena;
    vmm_switch(next->root_pt);
    switch_context(&prev->ctx, &next->ctx);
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
    uint64_t at = next_deadline / (1000000000UL / TIMEBASE_HZ) + 1;
    at = at < c->next_tick ? at : c->next_tick;
    if (at < c->timer_at) {
        c->timer_at = at;
        sbi_set_timer(at);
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
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        struct cpu *c = smp_cpu_by_id(h);
        if (c->idle_waiting) {
            c->idle_waiting = false;
            if (h != smp_hartid()) {
                smp_send_ipi(1UL << h);
            }
            break;
        }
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
    if (read_time() >= c->next_tick) {
        c->next_tick = read_time() + TIMER_INTERVAL;
    }
    c->timer_at = NO_DEADLINE;
    arm_timer_locked();
    spin_unlock(&proc_lock);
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
