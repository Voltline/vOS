// FILE: kernel/proc/ptrace.c
// ptrace(): tracer and tracee bookkeeping, the stops of a tracee, and access to its registers
// and memory. Register layouts and single-stepping are the architecture's (kernel/arch/).

#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "syscall.h"

#define NT_PRSTATUS 1
#define NT_PRFPREG  2

static struct trap_frame *user_frame(const struct process *p)
{
    return (struct trap_frame *)(uintptr_t)(p->kstack + PROC_KSTACK_SIZE - sizeof(struct trap_frame));
}

struct process *proc_find_task_locked(int tid)
{
    for_each_proc(p) {
        if (p->pid == tid && tid > 0 && p->group && p->state != PROC_UNUSED &&
            p->state != PROC_EXITED && p->state != PROC_ZOMBIE_THREAD) {
            return p;
        }
    }
    return NULL;
}

bool ptrace_may_access(const struct process *target)
{
    const struct proc_group *me = proc_current()->group;
    const struct proc_group *t = target->group;
    return me->euid == 0 || (me->euid == t->uid && me->euid == t->euid && me->euid == t->suid &&
                             me->egid == t->gid && me->egid == t->egid && me->egid == t->sgid);
}

// ===== Stops =====

static void notify_tracer_locked(struct process *p, int sig)
{
    struct process *tracer = proc_find_locked(p->tracer);
    if (!tracer) {
        return;
    }
    struct proc_group *tg = tracer->group;
    if (!(tg->sigactions[SIGCHLD].flags & SA_NOCLDSTOP)) {
        struct ksiginfo info = {.code = CLD_TRAPPED, .pid = p->pid, .uid = p->group->uid, .status = sig};
        signal_send_group_locked(tg, SIGCHLD, &info);
    }
    sched_wakeup_locked((uint64_t)(uintptr_t)tg);
}

static bool killed_locked(const struct process *p)
{
    return p->group->exiting || ((p->pending.set | p->group->pending.set) & SIGMASK(SIGKILL));
}

void ptrace_stop_locked(struct process *p, int status, int kind)
{
    if (!proc_find_locked(p->tracer)) {
        p->tracer = 0;
        return;
    }
    p->ptrace_status = status;
    p->ptrace_kind = (uint8_t)kind;
    p->ptrace_sig = 0;
    p->ptrace_stopped = true;
    p->ptrace_report = true;
    notify_tracer_locked(p, (status >> 8) & 0xff);
    while (p->ptrace_stopped && p->tracer && !killed_locked(p)) {
        p->state = PROC_STOPPED;
        sched_switch_locked();
    }
    p->ptrace_stopped = false;
    p->ptrace_report = false;
    if (p->group->exiting) {
        spin_unlock(&proc_lock);
        proc_exit_thread(p->group->exit_status);
    }
    if (killed_locked(p)) {
        spin_unlock(&proc_lock);
        proc_exit_group(SIGKILL);
    }
}

bool ptrace_syscall_entry(struct trap_frame *f)
{
    struct process *p = proc_current();
    spin_lock(&proc_lock);
    if (p->tracer && p->ptrace_resume == PTRACE_SYSCALL) {
        int sig = SIGTRAP | ((p->ptrace_opts & PTRACE_O_TRACESYSGOOD) ? 0x80 : 0);
        ptrace_stop_locked(p, sig << 8 | 0x7f, PTRACE_STOP_SYSCALL);
    }
    spin_unlock(&proc_lock);
    p->syscall_a0 = arch_syscall_arg(f, 0); // The tracer may have changed the arguments
    return arch_syscall_nr(f) != -1;
}

void ptrace_syscall_exit(struct trap_frame *f)
{
    (void)f;
    struct process *p = proc_current();
    spin_lock(&proc_lock);
    if (p->tracer && p->ptrace_event) {
        int event = p->ptrace_event;
        p->ptrace_event = 0;
        ptrace_stop_locked(p, (SIGTRAP | event << 8) << 8 | 0x7f, PTRACE_STOP_EVENT);
    }
    if (p->tracer && p->ptrace_resume == PTRACE_SYSCALL) {
        int sig = SIGTRAP | ((p->ptrace_opts & PTRACE_O_TRACESYSGOOD) ? 0x80 : 0);
        ptrace_stop_locked(p, sig << 8 | 0x7f, PTRACE_STOP_SYSCALL);
    }
    spin_unlock(&proc_lock);
}

static int clone_event(uint64_t flags)
{
    return (flags & CLONE_VFORK) ? PTRACE_EVENT_VFORK
         : (flags & 0xff) != SIGCHLD ? PTRACE_EVENT_CLONE : PTRACE_EVENT_FORK;
}

// Called before the new thread or process first runs: tracing options may pass it on.
void ptrace_attach_child_locked(struct process *parent, struct process *child, uint64_t flags)
{
    if (!parent->tracer || !(parent->ptrace_opts & (1U << clone_event(flags)))) {
        return;
    }
    child->tracer = parent->tracer;
    child->ptrace_opts = parent->ptrace_opts;
    child->ptrace_seized = parent->ptrace_seized;
    if (child->ptrace_seized) {
        child->ptrace_interrupt = true;
    } else {
        signal_send_thread_locked(child, SIGSTOP, &(struct ksiginfo){.code = SI_USER});
    }
}

void ptrace_note_clone(uint64_t flags, int child)
{
    struct process *p = proc_current();
    spin_lock(&proc_lock);
    int event = clone_event(flags);
    if (p->tracer && (p->ptrace_opts & (1U << event))) {
        p->ptrace_event = event;
        p->ptrace_msg = (uint64_t)child;
    }
    spin_unlock(&proc_lock);
}

void ptrace_note_exec(int old_tid)
{
    struct process *p = proc_current();
    spin_lock(&proc_lock);
    if (p->tracer) {
        p->ptrace_msg = (uint64_t)old_tid;
        if (p->ptrace_opts & PTRACE_O_TRACEEXEC) {
            p->ptrace_event = PTRACE_EVENT_EXEC;
        } else {
            signal_send_thread_locked(p, SIGTRAP, &(struct ksiginfo){.code = SI_USER});
        }
    }
    spin_unlock(&proc_lock);
}

// The tracer learns about exits through wait4() like a parent does. Threads, and processes it
// is not the parent of, leave a notice for it.
void ptrace_exit_locked(struct process *p, int status)
{
    struct process *tracer = p->tracer ? proc_find_locked(p->tracer) : NULL;
    if (tracer && (p->is_thread || p->tracer != p->parent_pid)) {
        struct ptrace_notice *n = (struct ptrace_notice *)kmalloc(sizeof(*n));
        if (n) {
            n->pid = p->pid;
            n->status = status;
            n->next = tracer->group->notices;
            tracer->group->notices = n;
            notify_tracer_locked(p, status & 0x7f ? status & 0x7f : (status >> 8) & 0xff);
        }
    }
    p->tracer = 0;
}

void ptrace_tracer_exit_locked(struct proc_group *g)
{
    for_each_proc(q) {
        if (q->tracer != g->tgid || q->state == PROC_UNUSED) {
            continue;
        }
        if ((q->ptrace_opts & PTRACE_O_EXITKILL) && q->group) {
            signal_send_group_locked(q->group, SIGKILL, &(struct ksiginfo){.code = SI_KERNEL});
        }
        q->tracer = 0;
        q->ptrace_opts = 0;
        q->ptrace_resume = 0;
        q->ptrace_stopped = false;
        if (q->state == PROC_STOPPED) {
            sched_wake_locked(q, 0);
        }
    }
    while (g->notices) {
        struct ptrace_notice *n = g->notices;
        g->notices = n->next;
        kfree(n);
    }
}

// ===== Memory =====

static struct mm *tracee_mm_locked(const struct process *t)
{
    struct mm *mm = t->group->mm;
    if (mm) {
        mm_get(mm);
    }
    return mm;
}

static long access_mm(struct mm *mm, vaddr_t va, void *buf, size_t len, bool write)
{
    if (!mm) {
        return -ESRCH;
    }
    long n = mm_access(mm, va, buf, len, write);
    mm_destroy(mm); // Drops the reference
    return n;
}

long proc_mem_access(int tid, vaddr_t va, void *buf, size_t len, bool write)
{
    spin_lock(&proc_lock);
    struct process *t = proc_find_task_locked(tid);
    long err = !t ? -ESRCH : !ptrace_may_access(t) ? -EACCES : 0;
    struct mm *mm = err == 0 ? tracee_mm_locked(t) : NULL;
    spin_unlock(&proc_lock);
    return err != 0 ? err : access_mm(mm, va, buf, len, write);
}

// ===== Single step =====

// ===== Single step =====

bool ptrace_step_trap(struct trap_frame *f)
{
    if (!arch_step_hit(f)) {
        return false;
    }
    if (proc_current()->tracer) {
        signal_force(SIGTRAP, TRAP_TRACE, arch_user_pc(f));
    }
    return true;
}

// ===== Requests =====

// A tracee of the caller in a ptrace stop, or NULL.
static struct process *stopped_tracee_locked(int pid)
{
    struct process *t = proc_find_task_locked(pid);
    if (t && t->tracer == proc_current()->tgid && t->ptrace_stopped && __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
        sched_wait_off_cpu_locked(t); // Its registers are saved once its hart switched away
        t = proc_find_task_locked(pid);
    }
    return t && t->tracer == proc_current()->tgid && t->ptrace_stopped ? t : NULL;
}

static void resume_locked(struct process *t, int how, int sig)
{
    t->ptrace_resume = (uint8_t)how;
    t->ptrace_sig = sig;
    t->ptrace_stopped = false;
    t->ptrace_report = false;
    if (t->state == PROC_STOPPED) {
        sched_wake_locked(t, 0);
    }
}

static long attach(int pid, bool seize, uint64_t options)
{
    struct process *cur = proc_current();
    if (seize && (options & ~(uint64_t)PTRACE_O_MASK)) {
        return -EINVAL;
    }
    spin_lock(&proc_lock);
    struct process *t = proc_find_task_locked(pid);
    long err = !t ? -ESRCH
             : t->tgid == cur->tgid || t->tgid == 1 || t->tracer ? -EPERM
             : !ptrace_may_access(t) ? -EPERM : 0;
    if (err == 0) {
        t->tracer = cur->tgid;
        t->ptrace_seized = seize;
        t->ptrace_opts = seize ? (uint32_t)options : 0;
        t->ptrace_resume = PTRACE_CONT;
        t->stop_gen_seen = t->group->stop_gen;
        if (!seize) {
            signal_send_thread_locked(t, SIGSTOP, &(struct ksiginfo){.code = SI_USER, .pid = cur->tgid});
        }
    }
    spin_unlock(&proc_lock);
    return err;
}

static long regset(int pid, int type, vaddr_t iov_va, bool set)
{
    struct process *cur = proc_current();
    uint64_t iov[2];
    if (!copy_from_user(cur->root_pt, iov, iov_va, sizeof(iov))) {
        return -EFAULT;
    }
    size_t size = arch_regset_size(type);
    if (size == 0) {
        return -EINVAL;
    }
    if (iov[1] % 8 != 0) {
        return -EINVAL; // Whole 8-byte slots only, which is how gdb learns the FP register width
    }
    size = iov[1] < size ? iov[1] : size;
    // Vector register sets are a few KiB: not on the kernel stack
    uint64_t *regs = kzalloc(ARCH_REGSET_WORDS * 8);
    if (!regs) {
        return -ENOMEM;
    }
    if (set && !copy_from_user(cur->root_pt, regs, iov[0], size)) {
        kfree(regs);
        return -EFAULT;
    }
    spin_lock(&proc_lock);
    struct process *t = stopped_tracee_locked(pid);
    if (!t) {
        spin_unlock(&proc_lock);
        kfree(regs);
        return -ESRCH;
    }
    struct trap_frame *f = user_frame(t);
    if (set) {
        arch_regset_set(type, f, t->fp, t->vec, regs, size);
    } else {
        arch_regset_get(type, f, t->fp, t->vec, regs);
    }
    spin_unlock(&proc_lock);
    iov[1] = size;
    bool ok = (set || copy_to_user(cur->root_pt, iov[0], regs, size)) &&
              copy_to_user(cur->root_pt, iov_va, iov, sizeof(iov));
    kfree(regs);
    return ok ? 0 : -EFAULT;
}

static long siginfo(int pid, vaddr_t va, bool set)
{
    struct process *cur = proc_current();
    uint32_t out[32];
    if (set && !copy_from_user(cur->root_pt, out, va, sizeof(out))) {
        return -EFAULT;
    }
    spin_lock(&proc_lock);
    struct process *t = stopped_tracee_locked(pid);
    long err = !t ? -ESRCH : t->ptrace_kind == PTRACE_STOP_GROUP ? -EINVAL : 0;
    if (err == 0 && set) {
        if (t->ptrace_kind == PTRACE_STOP_SIGNAL) {
            siginfo_from_user(&t->ptrace_info, out);
            t->ptrace_info_sig = (int)out[0];
        }
    } else if (err == 0 && t->ptrace_kind == PTRACE_STOP_SIGNAL) {
        siginfo_to_user(out, t->ptrace_info_sig, &t->ptrace_info);
    } else if (err == 0) {
        struct ksiginfo info = {.code = (t->ptrace_status >> 8) & 0xffff}; // SIGTRAP | event << 8
        siginfo_to_user(out, SIGTRAP, &info);
    }
    spin_unlock(&proc_lock);
    if (err == 0 && !set && !copy_to_user(cur->root_pt, va, out, sizeof(out))) {
        return -EFAULT;
    }
    return err;
}

// PTRACE_CONT, PTRACE_SYSCALL, PTRACE_SINGLESTEP, PTRACE_LISTEN, and PTRACE_DETACH
static long restart(long request, int pid, uint64_t data)
{
    int sig = (int)data;
    if (sig < 0 || sig >= NSIG) {
        return -EIO;
    }
    spin_lock(&proc_lock);
    struct process *t = stopped_tracee_locked(pid);
    struct trap_frame frame;
    struct mm *mm = NULL;
    if (t) {
        frame = *user_frame(t);
        mm = tracee_mm_locked(t);
    }
    spin_unlock(&proc_lock);
    if (!t || !mm) {
        if (mm) {
            mm_destroy(mm);
        }
        return -ESRCH;
    }
    // Only the tracer touches a stopped tracee's breakpoint.
    arch_step_cancel(t, mm);
    if (request == PTRACE_SINGLESTEP && arch_step_prepare(t, mm, &frame) < 0) {
        mm_destroy(mm);
        return -EIO;
    }
    mm_destroy(mm);

    spin_lock(&proc_lock);
    long err = 0;
    if (stopped_tracee_locked(pid) != t) {
        err = -ESRCH;
    } else if (request == PTRACE_LISTEN) {
        if (!t->ptrace_seized || t->ptrace_kind != PTRACE_STOP_GROUP) {
            err = -EIO;
        } else {
            t->ptrace_listen = true;
            resume_locked(t, PTRACE_CONT, 0);
        }
    } else if (request == PTRACE_DETACH) {
        t->tracer = 0;
        t->ptrace_opts = 0;
        t->ptrace_seized = false;
        resume_locked(t, 0, sig);
    } else {
        resume_locked(t, (int)request, sig);
    }
    spin_unlock(&proc_lock);
    return err;
}

long proc_ptrace(long request, int pid, vaddr_t addr, uint64_t data)
{
    struct process *cur = proc_current();
    switch (request) {
    case PTRACE_TRACEME: {
        spin_lock(&proc_lock);
        long err = cur->tracer || !proc_find_locked(cur->parent_pid) ? -EPERM : 0;
        if (err == 0) {
            cur->tracer = cur->parent_pid;
            cur->ptrace_resume = PTRACE_CONT;
        }
        spin_unlock(&proc_lock);
        return err;
    }
    case PTRACE_ATTACH:
    case PTRACE_SEIZE:
        return attach(pid, request == PTRACE_SEIZE, data);
    case PTRACE_KILL:
    case PTRACE_INTERRUPT: {
        spin_lock(&proc_lock);
        struct process *t = proc_find_task_locked(pid);
        long err = !t || t->tracer != cur->tgid ? -ESRCH : 0;
        if (err == 0 && request == PTRACE_KILL) {
            signal_send_group_locked(t->group, SIGKILL, &(struct ksiginfo){.code = SI_KERNEL});
        } else if (err == 0 && !t->ptrace_seized) {
            err = -EIO;
        } else if (err == 0 && !t->ptrace_stopped) {
            t->ptrace_interrupt = true;
            t->ptrace_listen = false;
            if (t->state == PROC_STOPPED || (t->state == PROC_SLEEPING && t->sleep_intr)) {
                sched_wake_locked(t, -EINTR);
            }
            smp_kick_others();
        }
        spin_unlock(&proc_lock);
        return err;
    }
    case PTRACE_CONT:
    case PTRACE_SYSCALL:
    case PTRACE_SINGLESTEP:
    case PTRACE_LISTEN:
    case PTRACE_DETACH:
        return restart(request, pid, data);
    case PTRACE_GETREGSET:
    case PTRACE_SETREGSET:
        return regset(pid, (int)addr, (vaddr_t)data, request == PTRACE_SETREGSET);
    case PTRACE_GETSIGINFO:
    case PTRACE_SETSIGINFO:
        return siginfo(pid, (vaddr_t)data, request == PTRACE_SETSIGINFO);
    default:
        break;
    }

    spin_lock(&proc_lock);
    struct process *t = stopped_tracee_locked(pid);
    if (!t) {
        spin_unlock(&proc_lock);
        return -ESRCH;
    }
    long err = 0;
    uint64_t msg = t->ptrace_msg;
    struct mm *mm = NULL;
    switch (request) {
    case PTRACE_SETOPTIONS:
        if (data & ~(uint64_t)PTRACE_O_MASK) {
            err = -EINVAL;
        } else {
            t->ptrace_opts = (uint32_t)data;
        }
        break;
    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA:
    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA:
        mm = tracee_mm_locked(t);
        break;
    case PTRACE_GETEVENTMSG:
        break;
    default:
        err = -EIO; // PEEKUSER and POKEUSER do not exist on RISC-V
        break;
    }
    spin_unlock(&proc_lock);
    if (err != 0 || request == PTRACE_SETOPTIONS) {
        return err;
    }
    if (request == PTRACE_GETEVENTMSG) {
        return copy_to_user(cur->root_pt, (vaddr_t)data, &msg, sizeof(msg)) ? 0 : -EFAULT;
    }
    uint64_t word = data;
    bool poke = request == PTRACE_POKETEXT || request == PTRACE_POKEDATA;
    long n = access_mm(mm, addr, &word, sizeof(word), poke);
    if (n != (long)sizeof(word)) {
        return n < 0 && n != -EIO ? n : -EIO;
    }
    if (!poke && !copy_to_user(cur->root_pt, (vaddr_t)data, &word, sizeof(word))) {
        return -EFAULT;
    }
    return 0;
}

// process_vm_readv() and process_vm_writev(): copy between the caller's buffers and another
// process's memory, with the permission ptrace needs.
long proc_process_vm(int pid, vaddr_t local_va, size_t local_count, vaddr_t remote_va,
                     size_t remote_count, uint64_t flags, bool write)
{
    struct process *cur = proc_current();
    if (flags != 0 || local_count > 1024 || remote_count > 1024) {
        return -EINVAL;
    }
    size_t bytes = (local_count + remote_count) * 2 * sizeof(uint64_t);
    uint64_t *iov = (uint64_t *)kmalloc(bytes + PAGE_SIZE);
    if (!iov) {
        return -ENOMEM;
    }
    uint64_t *local = iov;
    uint64_t *remote = iov + local_count * 2;
    uint8_t *bounce = (uint8_t *)(iov + (local_count + remote_count) * 2);
    long ret = 0;
    if ((local_count && !copy_from_user(cur->root_pt, local, local_va, local_count * 16)) ||
        (remote_count && !copy_from_user(cur->root_pt, remote, remote_va, remote_count * 16))) {
        ret = -EFAULT;
    }
    struct mm *mm = NULL;
    if (ret == 0) {
        spin_lock(&proc_lock);
        struct process *t = proc_find_locked(pid);
        ret = !t ? -ESRCH : !ptrace_may_access(t) ? -EPERM : 0;
        mm = ret == 0 ? tracee_mm_locked(t) : NULL;
        spin_unlock(&proc_lock);
        ret = ret == 0 && !mm ? -ESRCH : ret;
    }
    size_t done = 0;
    size_t li = 0;
    size_t loff = 0;
    for (size_t ri = 0; ret == 0 && ri < remote_count; ri++) {
        vaddr_t rva = remote[ri * 2];
        size_t rlen = remote[ri * 2 + 1];
        while (rlen > 0 && li < local_count) {
            size_t lleft = local[li * 2 + 1] - loff;
            if (lleft == 0) {
                li++;
                loff = 0;
                continue;
            }
            size_t n = rlen < lleft ? rlen : lleft;
            n = n < PAGE_SIZE ? n : PAGE_SIZE;
            vaddr_t lva = local[li * 2] + loff;
            long got;
            if (write) {
                got = copy_from_user(cur->root_pt, bounce, lva, n) ? mm_access(mm, rva, bounce, n, true) : -EFAULT;
            } else {
                got = mm_access(mm, rva, bounce, n, false);
                if (got > 0 && !copy_to_user(cur->root_pt, lva, bounce, (size_t)got)) {
                    got = -EFAULT;
                }
            }
            if (got <= 0) {
                ret = done > 0 ? 0 : -EFAULT;
                rlen = 0;
                ri = remote_count;
                break;
            }
            done += (size_t)got;
            rva += (size_t)got;
            rlen -= (size_t)got;
            loff += (size_t)got;
            if ((size_t)got < n) {
                ri = remote_count; // A partial transfer ends at the first unreadable byte
                break;
            }
        }
    }
    if (mm) {
        mm_destroy(mm);
    }
    kfree(iov);
    return ret < 0 ? ret : (long)done;
}
