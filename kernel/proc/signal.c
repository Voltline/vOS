// FILE: kernel/proc/signal.c
// POSIX signals: generation, stop/continue, delivery on Linux-layout frames, and sigreturn
// (the frame layout is the architecture's sigframe.h)

#include "proc_internal.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"
#include "sigframe.h"

void siginfo_to_user(uint32_t out[32], int sig, const struct ksiginfo *info)
{
    memset(out, 0, 128);
    out[0] = (uint32_t)sig;
    out[2] = (uint32_t)info->code;
    if (info->addr != 0) {
        memcpy(&out[4], &info->addr, sizeof(info->addr));
    } else {
        out[4] = (uint32_t)info->pid;
        out[5] = info->uid;
        uint64_t second = info->code < 0 ? info->value : (uint32_t)info->status;
        memcpy(&out[6], &second, sizeof(second));
    }
}

void siginfo_from_user(struct ksiginfo *info, const uint32_t in[32])
{
    *info = (struct ksiginfo){.code = (int)in[2], .pid = (int)in[4], .uid = in[5]};
    memcpy(&info->value, &in[6], sizeof(info->value));
}

// ===== Queues =====

static void enqueue_locked(struct sigpending *pending, struct sigqueued *q)
{
    struct sigqueued **link = &pending->head;
    while (*link) {
        link = &(*link)->next;
    }
    q->next = NULL;
    q->queue = pending;
    *link = q;
    pending->set |= SIGMASK(q->sig);
}

// Add a signal. Standard signals are pending at most once and keep the first information.
static int queue_signal_locked(struct sigpending *pending, int sig, const struct ksiginfo *info)
{
    if (sig < SIGRTMIN && (pending->set & SIGMASK(sig))) {
        return 0;
    }
    if (sig >= SIGRTMIN) {
        if (pending->rt_count >= SIGQUEUE_MAX) {
            return -EAGAIN;
        }
        pending->rt_count++;
    }
    struct sigqueued *q = (struct sigqueued *)kzalloc(sizeof(struct sigqueued));
    if (!q) {
        if (sig >= SIGRTMIN) {
            pending->rt_count--;
        }
        return -ENOMEM;
    }
    q->sig = sig;
    q->info = *info;
    enqueue_locked(pending, q);
    return 0;
}

void signal_unqueue_locked(struct sigqueued *q)
{
    struct sigpending *pending = q->queue;
    if (!pending) {
        return;
    }
    bool more = false; // Another instance of the signal is queued
    for (struct sigqueued **link = &pending->head; *link;) {
        if (*link == q) {
            *link = q->next;
        } else {
            more = more || (*link)->sig == q->sig;
            link = &(*link)->next;
        }
    }
    if (!more) {
        pending->set &= ~SIGMASK(q->sig);
    }
    q->queue = NULL;
    if (!q->last_overrun) {
        pending->rt_count -= q->sig >= SIGRTMIN;
        kfree(q);
    }
}

void signal_discard_locked(struct sigpending *pending, uint64_t set)
{
    for (struct sigqueued *q = pending->head, *next; q; q = next) {
        next = q->next;
        if (SIGMASK(q->sig) & set) {
            signal_unqueue_locked(q);
        }
    }
}

// ===== Generation =====

static bool default_ignored(int sig)
{
    return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT;
}

static bool is_ignored(const struct proc_group *g, int sig)
{
    vaddr_t h = g->sigactions[sig].handler;
    return h == SIG_IGN || (h == SIG_DFL && default_ignored(sig));
}

void signal_ignore_pending(struct proc_group *g, int sig)
{
    spin_lock(&proc_lock);
    if (is_ignored(g, sig)) {
        signal_discard_locked(&g->pending, SIGMASK(sig));
        for_each_proc(q) {
            if (q->state != PROC_UNUSED && q->group == g) {
                signal_discard_locked(&q->pending, SIGMASK(sig));
            }
        }
    }
    spin_unlock(&proc_lock);
}

bool signal_pending_locked(struct process *p)
{
    struct proc_group *g = p->group;
    bool stop = g && g->stopped && !(p->tracer && p->stop_gen_seen == g->stop_gen && !p->ptrace_listen);
    return g && (g->exiting || stop || p->ptrace_interrupt || (g->exec_tid != 0 && g->exec_tid != p->pid) || ((p->pending.set | g->pending.set) & ~p->sig_mask) != 0);
}

static void interrupt_locked(struct process *p)
{
    if (p->state == PROC_SLEEPING && p->sleep_intr) {
        sched_wake_locked(p, -EINTR);
    }
}

static void resume_group_locked(struct proc_group *g)
{
    if (!g->stopped) {
        return;
    }
    g->stopped = false;
    g->stop_report = false;
    for_each_proc(q) {
        if (q->group == g && q->state == PROC_STOPPED) {
            sched_wake_locked(q, 0);
        }
    }
}

// Send `sig` to thread `target`, or to any thread of `g` if `target` is NULL. `timer`, if not
// NULL, is the queue entry to use. Fails only if too many signals are queued.
static int send_locked(struct process *target, struct proc_group *g, int sig,
                       const struct ksiginfo *info, struct sigqueued *timer)
{
    if (sig == 0 || g->dead) {
        return 0;
    }
    uint64_t bit = SIGMASK(sig);

    // init only receives signals it has installed handlers for.
    if (g->tgid == 1 && g->sigactions[sig].handler == SIG_DFL) {
        return 0;
    }

    uint64_t cancelled = (sig == SIGCONT) ? SIG_STOP_MASK : (bit & SIG_STOP_MASK) ? SIGMASK(SIGCONT) : 0;
    if (cancelled) {
        signal_discard_locked(&g->pending, cancelled);
        for_each_proc(q) {
            if (q->group == g) {
                signal_discard_locked(&q->pending, cancelled);
            }
        }
    }
    if (sig == SIGCONT && g->pressure_frozen) {
        proc_pressure_thaw_locked(g);
    }
    if (sig == SIGCONT && g->stopped) {
        resume_group_locked(g);
        g->cont_report = true;
        signal_notify_parent_locked(proc_find_locked(g->tgid), CLD_CONTINUED, SIGCONT);
    }
    if (sig == SIGKILL) {
        resume_group_locked(g);
        for_each_proc(q) {
            if (q->group == g && q->state == PROC_STOPPED) {
                sched_wake_locked(q, 0); // Tracees in a ptrace stop
            }
        }
    }

    // Pick a thread to interrupt: one that does not block the signal, or waits for it.
    struct process *chosen = NULL;
    bool blocked = false;
    for_each_proc(p) {
        if (p->group != g || p->state == PROC_UNUSED || p->state == PROC_EXITED ||
            p->state == PROC_ZOMBIE_THREAD || (target && p != target)) {
            continue;
        }
        if (p->sigwait_set & bit) {
            chosen = p;
            blocked = true;
            break;
        }
        if (p->sig_mask & bit) {
            blocked = true;
        } else if (!chosen || (chosen->state != PROC_SLEEPING && p->state == PROC_SLEEPING)) {
            chosen = p;
        }
    }
    if (is_ignored(g, sig) && !blocked) {
        return 0;
    }

    struct sigpending *pending = target ? &target->pending : &g->pending;
    if (timer) {
        enqueue_locked(pending, timer);
    } else {
        int err = queue_signal_locked(pending, sig, info);
        if (err != 0) {
            return err;
        }
    }
    if (chosen) {
        interrupt_locked(chosen);
        if (chosen->state == PROC_RUNNING && chosen != proc_current()) {
            smp_kick_others();
        }
    }
    sched_wakeup_io_locked(&g->pending); // Readers of signalfd
    return 0;
}

void signal_send_group_locked(struct proc_group *g, int sig, const struct ksiginfo *info)
{
    send_locked(NULL, g, sig, info, NULL);
}

int signal_send_thread_locked(struct process *p, int sig, const struct ksiginfo *info)
{
    return send_locked(p, p->group, sig, info, NULL);
}

void signal_send_timer_locked(struct proc_group *g, int tid, struct sigqueued *q)
{
    struct process *target = tid != 0 ? proc_find_thread_locked(g, tid) : NULL;
    if (tid == 0 || target) {
        send_locked(target, g, q->sig, &q->info, q);
    }
}

void signal_notify_parent_locked(struct process *p, int code, int status)
{
    struct process *parent = p ? proc_find_locked(p->parent_pid) : NULL;
    if (!parent) {
        return;
    }
    struct proc_group *pg = parent->group;
    const struct proc_sigaction *sa = &pg->sigactions[SIGCHLD];
    bool exited = (code == CLD_EXITED || code == CLD_KILLED);
    if (exited && (p->orphan || sa->handler == SIG_IGN || (sa->flags & SA_NOCLDWAIT))) {
        p->auto_reap = true;
        proc_reap_wanted = true;
    }
    if (exited || !(sa->flags & SA_NOCLDSTOP)) {
        struct ksiginfo info = {.code = code, .pid = p->tgid, .uid = p->group->uid, .status = status};
        signal_send_group_locked(pg, SIGCHLD, &info);
    }
    sched_wakeup_locked((uint64_t)(uintptr_t)pg);
}

static struct ksiginfo user_info(int code)
{
    struct process *cur = proc_current();
    return (struct ksiginfo){.code = code, .pid = cur->tgid, .uid = cur->group ? cur->group->uid : 0};
}

// Unprivileged processes may only signal processes of the same user, or continue their session.
static bool may_signal(const struct proc_group *target, int sig)
{
    const struct proc_group *g = proc_current()->group;
    return !g || g->euid == 0 || g->euid == target->uid || g->euid == target->suid ||
           g->uid == target->uid || g->uid == target->suid || (sig == SIGCONT && g->sid == target->sid);
}

static int send_matching(int tgid, int pgid, int sig, const struct ksiginfo *info, bool privileged)
{
    if (sig < 0 || sig >= NSIG) {
        return -EINVAL;
    }
    int self = proc_current()->tgid;
    int ret = -ESRCH;
    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->state == PROC_UNUSED || p->is_thread || !p->group) {
            continue;
        }
        bool match = tgid > 0 ? p->tgid == tgid
                   : pgid > 0 ? p->group->pgid == pgid
                              : (p->tgid != 1 && p->tgid != self); // kill(-1, sig)
        if (!match) {
            continue;
        }
        int err = privileged || may_signal(p->group, sig) ? send_locked(NULL, p->group, sig, info, NULL) : -EPERM;
        ret = ret == 0 ? 0 : err;
    }
    spin_unlock(&proc_lock);
    return ret;
}

// Signals from a terminal need no permission.
int proc_send_pgrp_signal(int pgid, int sig)
{
    struct ksiginfo info = {.code = SI_KERNEL};
    return pgid > 0 ? send_matching(0, pgid, sig, &info, true) : -EINVAL;
}

static bool comm_is(const char *comm, const char *name)
{
    return strcmp(comm, name) == 0;
}

// Who is never a victim. Not decided by a name or by leading a session, which any process can
// get (prctl(PR_SET_NAME), setsid()): init, the processes a root process marked (launchd marks
// its services, vsession a user's session leader before it drops root), and root's own system
// daemons by name (a root process gains nothing by renaming itself).
static bool is_oom_protected(const struct proc_group *g)
{
    if (g->tgid <= 1 || g->oom_protected) {
        return true;
    }
    if (g->euid != 0) {
        return false;
    }
    const char *c = g->comm;
    return comm_is(c, "init") || comm_is(c, "login") ||
           comm_is(c, "vdisplay") || comm_is(c, "vsession") ||
           comm_is(c, "launchd") || comm_is(c, "dropbear") ||
           comm_is(c, "telnetd");
}

// Background and utility work goes first (design decision 3), then the largest. A process can
// only lower itself into these bands, so they give no way to shield oneself.
static int oom_tier(const struct process *p)
{
    return (p->qos == QOS_BACKGROUND || p->qos == QOS_UTILITY) ? 0 : 1;
}

int proc_oom_kill(struct mm *faulting_mm, int *killed_pid, char killed_comm[16], size_t *killed_rss_pages)
{
    struct ksiginfo info = {.code = SI_KERNEL};
    struct proc_group *best = NULL;
    size_t best_rss = 0;
    size_t best_mapped = 0;
    int best_tgid = 0;
    int best_tier = 0;

    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->state == PROC_UNUSED || p->is_thread || !p->group) {
            continue;
        }
        struct proc_group *g = p->group;
        if (g->dead || g->exiting || !g->mm || is_oom_protected(g)) {
            continue;
        }
        size_t mapped = 0, resident = 0;
        mm_usage(g->mm, &mapped, &resident);
        if (resident == 0 && mapped == 0) {
            continue;
        }
        int tier = oom_tier(p);
        bool better = !best || tier < best_tier ||
                      (tier == best_tier && resident > best_rss) ||
                      (tier == best_tier && resident == best_rss && mapped > best_mapped) ||
                      (tier == best_tier && resident == best_rss && mapped == best_mapped && g->tgid > best_tgid);
        if (better) {
            best_tier = tier;
            best = g;
            best_rss = resident;
            best_mapped = mapped;
            best_tgid = g->tgid;
        }
    }
    int ret = 0;
    if (best) {
        signal_send_group_locked(best, SIGKILL, &info);
        if (killed_pid) {
            *killed_pid = best->tgid;
        }
        if (killed_comm) {
            for (int i = 0; i < 15; i++) {
                killed_comm[i] = best->comm[i];
                if (!best->comm[i]) {
                    break;
                }
            }
            killed_comm[15] = '\0';
        }
        if (killed_rss_pages) {
            *killed_rss_pages = best_rss;
        }
        ret = (best->mm == faulting_mm) ? 1 : 2;
    }
    spin_unlock(&proc_lock);
    return ret;
}

// ===== Suspending background programs under memory pressure (Phase 27 decision 3) =====
//
// Before swap and before a victim is chosen, programs whose every thread runs in the background
// band are suspended and their memory is paged out: a program that does not run does not fault
// its pages back in. They resume once free memory is back above PRESSURE_THAW_FRACTION of RAM,
// when one of their threads is raised out of the background band (a QoS override, or the user
// bringing it forward), or on SIGCONT. The protected processes of is_oom_protected() are never
// suspended, nor a traced one, nor the program that is faulting.

#define PRESSURE_THAW_FRACTION 6 // Free memory above 1/6 of RAM resumes them
#define PRESSURE_CHECK_NS (250UL * 1000UL * 1000UL)

static int frozen_groups;
static uint64_t stat_suspends, stat_thaws;
static struct ktimer thaw_timer;

static bool all_background_locked(const struct proc_group *g)
{
    bool any = false;
    for_each_proc(q) {
        if (q->group != g || q->state == PROC_UNUSED || q->state == PROC_EXITED ||
            q->state == PROC_ZOMBIE_THREAD) {
            continue;
        }
        if (q->qos_eff != QOS_BACKGROUND) {
            return false;
        }
        any = true;
    }
    return any;
}

void proc_pressure_thaw_locked(struct proc_group *g)
{
    if (!g->pressure_frozen) {
        return;
    }
    g->pressure_frozen = false;
    frozen_groups--;
    stat_thaws++;
    for_each_proc(q) {
        if (q->group == g && q->state == PROC_STOPPED) {
            sched_wake_locked(q, 0); // A job-control stop puts it back
        }
    }
}

static void thaw_timer_fire(struct ktimer *t, uint64_t count)
{
    (void)t;
    (void)count;
    if (frozen_groups == 0 || pmm_free_pages() < pmm_total_pages() / PRESSURE_THAW_FRACTION) {
        return;
    }
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->group && p->group->pressure_frozen) {
            proc_pressure_thaw_locked(p->group);
        }
    }
}

int proc_pressure_suspend(struct mm *faulting_mm, struct mm **mms, int max)
{
    int n = 0, fresh = 0;
    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (n == max) {
            break;
        }
        if (p->state == PROC_UNUSED || p->is_thread || !p->group || p->tracer) {
            continue;
        }
        struct proc_group *g = p->group;
        if (g->dead || g->exiting || !g->mm || g->mm == faulting_mm) {
            continue;
        }
        if (!g->pressure_frozen) {
            if (is_oom_protected(g) || !all_background_locked(g)) {
                continue;
            }
            g->pressure_frozen = true;
            frozen_groups++;
            stat_suspends++;
            fresh++;
        }
        mm_get(g->mm);
        mms[n++] = g->mm;
    }
    if (fresh > 0) {
        smp_kick_others(); // Its running threads stop at their next return to user mode
        if (thaw_timer.expires == 0) {
            thaw_timer.fire = thaw_timer_fire;
            timer_set_locked(&thaw_timer, CLOCK_MONOTONIC, false, PRESSURE_CHECK_NS, PRESSURE_CHECK_NS);
        }
    }
    spin_unlock(&proc_lock);
    return n;
}

void proc_pressure_stats(uint64_t *suspended_now, uint64_t *suspends, uint64_t *thaws)
{
    *suspended_now = (uint64_t)__atomic_load_n(&frozen_groups, __ATOMIC_RELAXED);
    *suspends = __atomic_load_n(&stat_suspends, __ATOMIC_RELAXED);
    *thaws = __atomic_load_n(&stat_thaws, __ATOMIC_RELAXED);
}

void proc_signal_hangup(int sid, int pgid)
{
    struct ksiginfo info = {.code = SI_KERNEL};
    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->group && !p->group->dead &&
            (p->tgid == sid || (pgid > 0 && p->group->pgid == pgid))) {
            send_locked(NULL, p->group, SIGHUP, &info, NULL);
            send_locked(NULL, p->group, SIGCONT, &info, NULL);
        }
    }
    spin_unlock(&proc_lock);
}

int proc_send_signal(int target_pid, int sig)
{
    struct ksiginfo info = user_info(SI_USER);
    if (target_pid > 0) {
        return send_matching(target_pid, 0, sig, &info, false);
    }
    if (target_pid == 0) {
        return send_matching(0, proc_current()->group->pgid, sig, &info, false);
    }
    return send_matching(0, target_pid == -1 ? 0 : -target_pid, sig, &info, false);
}

static int send_thread(int tgid, int tid, int sig, const struct ksiginfo *info)
{
    if (sig < 0 || sig >= NSIG || tid <= 0) {
        return -EINVAL;
    }
    int ret = -ESRCH;
    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->pid == tid && p->group && p->state != PROC_UNUSED && p->state != PROC_EXITED &&
            p->state != PROC_ZOMBIE_THREAD && (tgid <= 0 || p->tgid == tgid)) {
            ret = may_signal(p->group, sig) ? send_locked(p, p->group, sig, info, NULL) : -EPERM;
            break;
        }
    }
    spin_unlock(&proc_lock);
    return ret;
}

int proc_send_thread_signal(int tgid, int tid, int sig)
{
    struct ksiginfo info = user_info(SI_TKILL);
    return send_thread(tgid, tid, sig, &info);
}

int proc_sigqueue(int tgid, int tid, int sig, const struct ksiginfo *info)
{
    // Only a process itself may claim that a signal comes from kill() or the kernel.
    if ((info->code >= 0 || info->code == SI_TKILL) && tgid != proc_current()->tgid) {
        return -EPERM;
    }
    if (tgid <= 0) {
        return -EINVAL;
    }
    return tid != 0 ? send_thread(tgid, tid, sig, info) : send_matching(tgid, 0, sig, info, false);
}

// Raise a signal for a fault in the current thread. It cannot be blocked or ignored.
void signal_force(int sig, int code, vaddr_t addr)
{
    struct process *p = proc_current();
    spin_lock(&proc_lock);
    if ((p->sig_mask & SIGMASK(sig)) || p->group->sigactions[sig].handler == SIG_IGN) {
        p->group->sigactions[sig].handler = SIG_DFL;
        p->sig_mask &= ~SIGMASK(sig);
    }
    struct ksiginfo info = {.code = code, .addr = addr};
    signal_discard_locked(&p->pending, SIGMASK(sig));
    queue_signal_locked(&p->pending, sig, &info);
    spin_unlock(&proc_lock);
}

// ===== Queries used by the TTY for job control =====

bool signal_blocked_or_ignored(int sig)
{
    struct process *p = proc_current();
    return (p->sig_mask & SIGMASK(sig)) || p->group->sigactions[sig].handler == SIG_IGN;
}

// A process group is orphaned if no member has a parent in another group of the same session.
static bool pgrp_orphaned_locked(int pgid)
{
    for_each_proc(p) {
        if (p->state == PROC_UNUSED || p->is_thread || !p->group || p->group->dead ||
            p->group->pgid != pgid) {
            continue;
        }
        struct process *parent = proc_find_locked(p->parent_pid);
        if (parent && parent->group->pgid != pgid && parent->group->sid == p->group->sid) {
            return false;
        }
    }
    return true;
}

bool proc_pgrp_orphaned(int pgid)
{
    spin_lock(&proc_lock);
    bool ret = pgrp_orphaned_locked(pgid);
    spin_unlock(&proc_lock);
    return ret;
}

void signal_mark_stopped_groups_locked(int sid)
{
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->group && p->group->stopped &&
            p->group->sid == sid && !pgrp_orphaned_locked(p->group->pgid)) {
            p->group->orphan_watch = true;
        }
    }
}

// Nobody can continue a stopped group once it is orphaned, so wake it with SIGHUP.
void signal_orphaned_groups_locked(void)
{
    struct ksiginfo info = {.code = SI_KERNEL};
    for_each_proc(p) {
        struct proc_group *g = p->is_thread ? NULL : p->group;
        if (!g || !g->orphan_watch) {
            continue;
        }
        g->orphan_watch = false;
        if (!g->dead && pgrp_orphaned_locked(g->pgid)) {
            send_locked(NULL, g, SIGHUP, &info, NULL);
            send_locked(NULL, g, SIGCONT, &info, NULL);
        }
    }
}

bool pgrp_in_session_locked(int pgid, int sid)
{
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->group && p->group->pgid == pgid &&
            p->group->sid == sid) {
            return true;
        }
    }
    return false;
}

bool proc_pgrp_in_session(int pgid, int sid)
{
    spin_lock(&proc_lock);
    bool ret = pgrp_in_session_locked(pgid, sid);
    spin_unlock(&proc_lock);
    return ret;
}

uint64_t proc_sigpending(void)
{
    struct process *p = proc_current();
    return (p->pending.set | p->group->pending.set) & p->sig_mask;
}

// ===== Delivery =====

int signal_dequeue_locked(struct process *p, uint64_t allowed, struct ksiginfo *info)
{
    struct proc_group *g = p->group;
    uint64_t ready = (p->pending.set | g->pending.set) & allowed;
    if (!ready) {
        return 0;
    }
    int sig = (ready & SIGMASK(SIGKILL)) ? SIGKILL : __builtin_ctzl(ready) + 1;
    // Synchronous faults must be handled before asynchronous signals.
    uint64_t faults = ready & p->pending.set &
        (SIGMASK(SIGSEGV) | SIGMASK(SIGBUS) | SIGMASK(SIGILL) | SIGMASK(SIGTRAP) | SIGMASK(SIGFPE));
    if (sig != SIGKILL && faults) {
        sig = __builtin_ctzl(faults) + 1;
    }
    struct sigqueued *q = (p->pending.set & SIGMASK(sig)) ? p->pending.head : g->pending.head;
    while (q->sig != sig) {
        q = q->next;
    }
    *info = q->info;
    if (q->last_overrun) {
        *q->last_overrun = (int)info->uid;
    }
    signal_unqueue_locked(q);
    return sig;
}

long proc_sigtimedwait(uint64_t set, uint64_t deadline, struct ksiginfo *info)
{
    struct process *p = proc_current();
    set &= ~SIG_UNMASKABLE;
    spin_lock(&proc_lock);
    long ret = signal_dequeue_locked(p, set, info);
    if (ret == 0) {
        p->sigwait_set = set;
        int why = sched_sleep_locked((uint64_t)(uintptr_t)&p->sigwait_set, deadline, true);
        p->sigwait_set = 0;
        ret = signal_dequeue_locked(p, set, info);
        if (ret == 0) {
            ret = (why == -ETIMEDOUT) ? -EAGAIN : -EINTR;
        }
    }
    spin_unlock(&proc_lock);
    return ret;
}

static void restart_syscall(struct trap_frame *f, struct process *p)
{
    arch_syscall_set_arg0(f, p->syscall_a0);
    arch_set_user_pc(f, arch_user_pc(f) - ARCH_SYSCALL_INSN_SIZE);
    p->restarting = true;
}

static bool push_frame(struct trap_frame *f, struct process *p, int sig,
                       const struct proc_sigaction *sa, const struct ksiginfo *info, uint64_t mask)
{
    vaddr_t sp = arch_user_sp(f);
    bool on_alt = p->altstack_size != 0 && sp > p->altstack_sp &&
                  sp - p->altstack_sp <= p->altstack_size;
    if ((sa->flags & SA_ONSTACK) && p->altstack_size != 0 && !on_alt) {
        sp = p->altstack_sp + p->altstack_size;
    }
    vaddr_t frame_va = (sp - sizeof(struct rt_sigframe)) & ~15UL;

    // Frames with room for vector registers are too large for the kernel stack.
    struct rt_sigframe *sf = kzalloc(sizeof(*sf));
    if (!sf) {
        return false;
    }
    siginfo_to_user(sf->info, sig, info);
    sf->uc.ss_sp = p->altstack_sp;
    sf->uc.ss_size = p->altstack_size;
    sf->uc.ss_flags = p->altstack_size == 0 ? SS_DISABLE : on_alt ? SS_ONSTACK : 0;
    sf->uc.uc_sigmask[0] = mask;
    arch_sigframe_save(sf, f);
    bool ok = copy_to_user(p->root_pt, frame_va, sf, sizeof(*sf));
    kfree(sf);
    if (!ok) {
        return false;
    }

    arch_signal_enter(f, frame_va, sa->handler, sig);
    return true;
}

static void stop_group_locked(struct process *p, int sig)
{
    struct proc_group *g = p->group;
    g->stopped = true;
    g->stop_gen++;
    g->stop_sig = sig;
    g->stop_report = true;
    g->cont_report = false;
    for_each_proc(q) {
        if (q->group == g && q != p) {
            interrupt_locked(q);
        }
    }
    smp_kick_others();
    signal_notify_parent_locked(proc_find_locked(g->tgid), CLD_STOPPED, sig);
}

// Act on pending signals before returning to user mode, and settle interrupted syscalls.
void signal_deliver(struct trap_frame *f)
{
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    if (!g) {
        return;
    }
    long result = p->in_syscall ? (long)arch_syscall_ret(f) : 0;
    bool interrupted = result == -ERESTARTSYS || result == -ERESTARTNOHAND;

    // Nearly every return to user mode has nothing to do: look without proc_lock first. A
    // signal sent just after this look is no later than one sent just after the locked look
    // below unlocks: it is acted on at the next trap either way.
    if (!interrupted && !p->restore_mask && !__atomic_load_n(&g->exiting, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g->exec_tid, __ATOMIC_RELAXED) == 0 && !__atomic_load_n(&p->ptrace_interrupt, __ATOMIC_RELAXED) &&
        !__atomic_load_n(&p->ptrace_listen, __ATOMIC_RELAXED) &&
        !__atomic_load_n(&g->stopped, __ATOMIC_RELAXED) && !__atomic_load_n(&g->pressure_frozen, __ATOMIC_RELAXED) &&
        ((__atomic_load_n(&p->pending.set, __ATOMIC_RELAXED) | __atomic_load_n(&g->pending.set, __ATOMIC_RELAXED)) &
         ~(p->sig_mask & ~SIG_UNMASKABLE)) == 0) {
        p->in_syscall = false;
        return;
    }

    spin_lock(&proc_lock);
    for (;;) {
        if (g->exiting || (g->exec_tid != 0 && g->exec_tid != p->pid)) {
            spin_unlock(&proc_lock);
            proc_exit_thread(g->exit_status);
        }
        if (p->tracer && p->ptrace_interrupt) {
            p->ptrace_interrupt = false;
            p->ptrace_listen = false;
            ptrace_stop_locked(p, (SIGTRAP | PTRACE_EVENT_STOP << 8) << 8 | 0x7f, PTRACE_STOP_EVENT);
            continue;
        }
        if (g->pressure_frozen && !p->tracer &&
            !((p->pending.set | g->pending.set) & SIGMASK(SIGKILL))) {
            p->state = PROC_STOPPED; // Until proc_pressure_thaw_locked() or SIGKILL
            sched_switch_locked();
            continue;
        }
        if (g->stopped) {
            if (p->tracer && p->stop_gen_seen != g->stop_gen) {
                // A tracee reports the group stop, then runs on if the tracer resumes it.
                p->stop_gen_seen = g->stop_gen;
                int event = p->ptrace_seized ? PTRACE_EVENT_STOP : 0;
                ptrace_stop_locked(p, (g->stop_sig | event << 8) << 8 | 0x7f, PTRACE_STOP_GROUP);
                continue;
            }
            if (!p->tracer || p->ptrace_listen) {
                p->state = PROC_STOPPED;
                sched_switch_locked();
                continue;
            }
        } else {
            p->ptrace_listen = false;
        }

        struct ksiginfo info;
        int sig = signal_dequeue_locked(p, ~p->sig_mask | SIG_UNMASKABLE, &info);
        if (sig == 0) {
            break;
        }
        if (p->tracer && sig != SIGKILL) {
            // Signal-delivery stop: the tracer may suppress or replace the signal.
            p->ptrace_info = info;
            p->ptrace_info_sig = sig;
            ptrace_stop_locked(p, sig << 8 | 0x7f, PTRACE_STOP_SIGNAL);
            int chosen = p->ptrace_sig;
            if (chosen == 0) {
                continue;
            }
            info = chosen == p->ptrace_info_sig ? p->ptrace_info
                                                : (struct ksiginfo){.code = SI_USER, .pid = p->tracer};
            sig = chosen;
            if (p->sig_mask & SIGMASK(sig) & ~SIG_UNMASKABLE) {
                queue_signal_locked(&p->pending, sig, &info);
                continue;
            }
            if (sig == SIGKILL) {
                spin_unlock(&proc_lock);
                proc_exit_group(SIGKILL);
            }
        }
        struct proc_sigaction sa = g->sigactions[sig];
        if (sig != SIGKILL && sig != SIGSTOP && is_ignored(g, sig)) {
            continue;
        }
        if (sa.handler == SIG_DFL || sig == SIGKILL || sig == SIGSTOP) {
            if (SIGMASK(sig) & SIG_STOP_MASK) {
                if (sig == SIGSTOP || !pgrp_orphaned_locked(g->pgid)) {
                    stop_group_locked(p, sig);
                }
                continue;
            }
            spin_unlock(&proc_lock);
            proc_exit_group(sig);
        }

        if (interrupted) {
            if (result == -ERESTARTSYS && (sa.flags & SA_RESTART)) {
                restart_syscall(f, p);
            } else {
                arch_syscall_set_ret(f, (uint64_t)-EINTR);
            }
        }
        if (sa.flags & SA_RESETHAND) {
            g->sigactions[sig].handler = SIG_DFL;
        }
        uint64_t mask = p->restore_mask ? p->saved_mask : p->sig_mask;
        p->restore_mask = false;
        spin_unlock(&proc_lock); // Writing to the user stack may fault pages in
        if (!push_frame(f, p, sig, &sa, &info, mask)) {
            proc_exit_group(SIGSEGV);
        }
        p->sig_mask |= sa.mask;
        if (!(sa.flags & SA_NODEFER)) {
            p->sig_mask |= SIGMASK(sig);
        }
        p->sig_mask &= ~SIG_UNMASKABLE;
        p->in_syscall = false;
        return;
    }
    if (interrupted) {
        restart_syscall(f, p);
    }
    if (p->restore_mask) {
        p->sig_mask = p->saved_mask;
        p->restore_mask = false;
    }
    p->in_syscall = false;
    spin_unlock(&proc_lock);
}

void signal_return(struct trap_frame *f)
{
    struct process *p = proc_current();
    struct rt_sigframe *sf = kzalloc(sizeof(*sf));
    if (!sf || !copy_from_user(p->root_pt, sf, arch_user_sp(f), sizeof(*sf))) {
        kfree(sf);
        proc_exit_group(SIGSEGV);
    }
    arch_sigframe_restore(f, sf);
    p->sig_mask = sf->uc.uc_sigmask[0] & ~SIG_UNMASKABLE;
    kfree(sf);
}
