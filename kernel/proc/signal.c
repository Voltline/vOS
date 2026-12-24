// FILE: kernel/proc/signal.c
// POSIX signals: generation, stop/continue, delivery on Linux-layout frames, and sigreturn

#include "proc_internal.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"

// ===== User ABI (matches Linux and musl on riscv64) =====

struct rt_ucontext {
    uint64_t uc_flags;
    uint64_t uc_link;
    uint64_t ss_sp;
    int32_t ss_flags;
    uint32_t ss_pad;
    uint64_t ss_size;
    uint64_t uc_sigmask[16];
    uint64_t pad;
    uint64_t gregs[32]; // pc, x1..x31
    uint64_t fpregs[66]; // f0..f31, fcsr, then room for the Q extension
} __attribute__((aligned(16)));

struct rt_sigframe {
    uint32_t info[32]; // siginfo_t
    struct rt_ucontext uc;
};

// trap_frame word index of x1..x31
static const uint8_t greg_index[32] = {
    [1] = 0, [2] = 30, [3] = 1, [4] = 2, [5] = 3, [6] = 4, [7] = 5, [8] = 18, [9] = 19,
    [10] = 10, [11] = 11, [12] = 12, [13] = 13, [14] = 14, [15] = 15, [16] = 16, [17] = 17,
    [18] = 20, [19] = 21, [20] = 22, [21] = 23, [22] = 24, [23] = 25, [24] = 26, [25] = 27,
    [26] = 28, [27] = 29, [28] = 6, [29] = 7, [30] = 8, [31] = 9,
};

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
    f->a0 = p->syscall_a0;
    f->sepc -= 4;
    p->restarting = true;
}

static bool push_frame(struct trap_frame *f, struct process *p, int sig,
                       const struct proc_sigaction *sa, const struct ksiginfo *info, uint64_t mask)
{
    vaddr_t sp = f->sp;
    bool on_alt = p->altstack_size != 0 && sp > p->altstack_sp &&
                  sp - p->altstack_sp <= p->altstack_size;
    if ((sa->flags & SA_ONSTACK) && p->altstack_size != 0 && !on_alt) {
        sp = p->altstack_sp + p->altstack_size;
    }
    vaddr_t frame_va = (sp - sizeof(struct rt_sigframe)) & ~15UL;

    struct rt_sigframe sf;
    memset(&sf, 0, sizeof(sf));
    siginfo_to_user(sf.info, sig, info);
    sf.uc.ss_sp = p->altstack_sp;
    sf.uc.ss_size = p->altstack_size;
    sf.uc.ss_flags = p->altstack_size == 0 ? SS_DISABLE : on_alt ? SS_ONSTACK : 0;
    sf.uc.uc_sigmask[0] = mask;
    const uint64_t *regs = (const uint64_t *)(const void *)f;
    sf.uc.gregs[0] = f->sepc;
    for (int i = 1; i < 32; i++) {
        sf.uc.gregs[i] = regs[greg_index[i]];
    }
    fp_save(sf.uc.fpregs);
    if (!copy_to_user(p->root_pt, frame_va, &sf, sizeof(sf))) {
        return false;
    }

    f->sp = frame_va;
    f->ra = USER_SIGTRAMP_VA;
    f->sepc = sa->handler;
    f->a0 = (uint64_t)sig;
    f->a1 = frame_va + offsetof(struct rt_sigframe, info);
    f->a2 = frame_va + offsetof(struct rt_sigframe, uc);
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
    long result = p->in_syscall ? (long)f->a0 : 0;
    bool interrupted = result == -ERESTARTSYS || result == -ERESTARTNOHAND;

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
                f->a0 = (uint64_t)-EINTR;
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
    struct rt_sigframe sf;
    if (!copy_from_user(p->root_pt, &sf, f->sp, sizeof(sf))) {
        proc_exit_group(SIGSEGV);
    }
    uint64_t *regs = (uint64_t *)(void *)f;
    f->sepc = sf.uc.gregs[0] & ~1UL;
    for (int i = 1; i < 32; i++) {
        regs[greg_index[i]] = sf.uc.gregs[i];
    }
    fp_restore(sf.uc.fpregs);
    p->sig_mask = sf.uc.uc_sigmask[0] & ~SIG_UNMASKABLE;
}
