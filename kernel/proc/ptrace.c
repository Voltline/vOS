// FILE: kernel/proc/ptrace.c
// ptrace(): tracer and tracee bookkeeping, the stops of a tracee, and access to its registers
// and memory. RISC-V has no hardware single step, so PTRACE_SINGLESTEP plants a c.ebreak at the
// next instruction.

#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "syscall.h"

#define NT_PRSTATUS 1
#define NT_PRFPREG  2
#define REGS_SIZE   (32 * 8)  // struct user_regs_struct: pc, then x1..x31
#define FPREGS_SIZE (33 * 8)  // struct __riscv_d_ext_state: f0..f31 and fcsr
#define C_EBREAK    0x9002U

// Trap frame offsets of x1..x31, in units of 8 bytes
static const uint8_t reg_slot[32] = {
    [1] = 0, [2] = 30, [3] = 1, [4] = 2, [5] = 3, [6] = 4, [7] = 5, [8] = 18, [9] = 19,
    [10] = 10, [11] = 11, [12] = 12, [13] = 13, [14] = 14, [15] = 15, [16] = 16, [17] = 17,
    [18] = 20, [19] = 21, [20] = 22, [21] = 23, [22] = 24, [23] = 25, [24] = 26, [25] = 27,
    [26] = 28, [27] = 29, [28] = 6, [29] = 7, [30] = 8, [31] = 9,
};

static struct trap_frame *user_frame(const struct process *p)
{
    return (struct trap_frame *)(uintptr_t)(p->kstack + PROC_KSTACK_SIZE - sizeof(struct trap_frame));
}

static uint64_t get_reg(const struct trap_frame *f, unsigned r)
{
    return r == 0 ? 0 : ((const uint64_t *)(const void *)f)[reg_slot[r & 31]];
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
    p->syscall_a0 = f->a0; // The tracer may have changed the arguments
    return (long)f->a7 != -1;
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

static int64_t sext(uint64_t v, int bits)
{
    return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

// Where the instruction at f->sepc goes next, evaluating branches with the current registers.
static vaddr_t next_pc(const struct trap_frame *f, uint32_t insn)
{
    vaddr_t pc = f->sepc;
    if ((insn & 3) != 3) { // Compressed
        uint32_t c = insn & 0xffff;
        uint32_t op = c & 3;
        uint32_t funct3 = c >> 13;
        if (op == 1 && funct3 == 5) { // c.j
            uint64_t imm = ((c >> 1) & 0x800) | ((c >> 7) & 0x10) | ((c >> 1) & 0x300) | ((c << 2) & 0x400) |
                           ((c >> 1) & 0x40) | ((c << 1) & 0x80) | ((c >> 2) & 0xe) | ((c << 3) & 0x20);
            return pc + (vaddr_t)sext(imm, 12);
        }
        if (op == 1 && funct3 >= 6) { // c.beqz, c.bnez
            uint64_t imm = ((c >> 4) & 0x100) | ((c >> 7) & 0x18) | ((c << 1) & 0xc0) | ((c >> 2) & 6) |
                           ((c << 3) & 0x20);
            bool zero = get_reg(f, 8 + ((c >> 7) & 7)) == 0;
            return zero == (funct3 == 6) ? pc + (vaddr_t)sext(imm, 9) : pc + 2;
        }
        if (op == 2 && funct3 == 4 && ((c >> 2) & 31) == 0 && ((c >> 7) & 31) != 0) { // c.jr, c.jalr
            return get_reg(f, (c >> 7) & 31) & ~1UL;
        }
        return pc + 2;
    }
    uint32_t opcode = insn & 0x7f;
    unsigned rs1 = (insn >> 15) & 31;
    unsigned rs2 = (insn >> 20) & 31;
    if (opcode == 0x6f) { // jal
        uint64_t imm = ((uint64_t)(insn >> 31) << 20) | ((insn >> 21) & 0x3ff) << 1 | ((insn >> 20) & 1) << 11 |
                       (insn & 0xff000);
        return pc + (vaddr_t)sext(imm, 21);
    }
    if (opcode == 0x67) { // jalr
        return (get_reg(f, rs1) + (vaddr_t)sext(insn >> 20, 12)) & ~1UL;
    }
    if (opcode == 0x63) { // Branches
        uint64_t imm = ((uint64_t)(insn >> 31) << 12) | ((insn >> 25) & 0x3f) << 5 | ((insn >> 8) & 0xf) << 1 |
                       ((insn >> 7) & 1) << 11;
        uint64_t a = get_reg(f, rs1);
        uint64_t b = get_reg(f, rs2);
        bool taken;
        switch ((insn >> 12) & 7) {
        case 0: taken = a == b; break;
        case 1: taken = a != b; break;
        case 4: taken = (int64_t)a < (int64_t)b; break;
        case 5: taken = (int64_t)a >= (int64_t)b; break;
        case 6: taken = a < b; break;
        case 7: taken = a >= b; break;
        default: taken = false; break;
        }
        return taken ? pc + (vaddr_t)sext(imm, 13) : pc + 4;
    }
    return pc + 4;
}

// Take out a single-step breakpoint that is still planted.
static void unplant(struct process *t, struct mm *mm)
{
    if (t->stepping) {
        mm_access(mm, t->step_addr, &t->step_insn, sizeof(t->step_insn), true);
        t->stepping = false;
    }
}

bool ptrace_step_trap(struct trap_frame *f)
{
    struct process *p = proc_current();
    if (!p->stepping || f->sepc != p->step_addr) {
        return false;
    }
    unplant(p, p->group->mm);
    if (p->tracer) {
        signal_force(SIGTRAP, TRAP_TRACE, f->sepc);
    }
    return true;
}

// ===== Requests =====

// A tracee of the caller in a ptrace stop, or NULL.
static struct process *stopped_tracee_locked(int pid)
{
    struct process *t = proc_find_task_locked(pid);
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
    size_t size = type == NT_PRSTATUS ? REGS_SIZE : type == NT_PRFPREG ? FPREGS_SIZE : 0;
    if (size == 0) {
        return -EINVAL;
    }
    if (iov[1] % 8 != 0) {
        return -EINVAL; // Whole 8-byte slots only, which is how gdb learns the FP register width
    }
    size = iov[1] < size ? iov[1] : size;
    uint64_t regs[33] = {0};
    if (set && !copy_from_user(cur->root_pt, regs, iov[0], size)) {
        return -EFAULT;
    }
    spin_lock(&proc_lock);
    struct process *t = stopped_tracee_locked(pid);
    if (!t) {
        spin_unlock(&proc_lock);
        return -ESRCH;
    }
    struct trap_frame *f = user_frame(t);
    uint64_t *slots = (uint64_t *)(void *)f;
    if (type == NT_PRFPREG) {
        if (set) {
            memcpy(t->fp, regs, size);
        } else {
            memcpy(regs, t->fp, size);
        }
    } else if (set) {
        uint64_t all[32];
        all[0] = f->sepc;
        for (int i = 1; i < 32; i++) {
            all[i] = slots[reg_slot[i]];
        }
        memcpy(all, regs, size);
        f->sepc = all[0];
        for (int i = 1; i < 32; i++) {
            slots[reg_slot[i]] = all[i];
        }
    } else {
        regs[0] = f->sepc;
        for (int i = 1; i < 32; i++) {
            regs[i] = slots[reg_slot[i]];
        }
    }
    spin_unlock(&proc_lock);
    iov[1] = size;
    if ((!set && !copy_to_user(cur->root_pt, iov[0], regs, size)) ||
        !copy_to_user(cur->root_pt, iov_va, iov, sizeof(iov))) {
        return -EFAULT;
    }
    return 0;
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
    unplant(t, mm);
    if (request == PTRACE_SINGLESTEP) {
        uint32_t insn = 0;
        if (mm_access(mm, frame.sepc, &insn, 2, false) != 2 ||
            ((insn & 3) == 3 && mm_access(mm, frame.sepc + 2, (uint8_t *)&insn + 2, 2, false) != 2)) {
            mm_destroy(mm);
            return -EIO;
        }
        vaddr_t next = next_pc(&frame, insn);
        uint16_t bp = C_EBREAK;
        if (mm_access(mm, next, &t->step_insn, 2, false) == 2 && mm_access(mm, next, &bp, 2, true) == 2) {
            t->step_addr = next;
            t->stepping = true;
        }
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
