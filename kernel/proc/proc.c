// FILE: kernel/proc/proc.c
// Process/thread lifecycle: spawn, fork, execve, wait, exit, FD tables, and process groups

#include "proc_internal.h"
#include "elf.h"
#include "kernel.h"
#include "kcov.h"
#include "mm.h"
#include "random.h"
#include "smp.h"
#include "syscall.h"
#include "tty.h"
#include "trace.h"
#include "workqueue.h"

struct process *proc_list;
static struct process *proc_list_tail;
int proc_count;
static struct process idle_procs[SMP_MAX_HARTS];
int proc_last_pid = 0;

static void fd_table_free(struct proc_group *g);

static void user_proc_trampoline(void)
{
    // Finish the switch to us. Interrupts stay disabled until trap_return() enters user mode.
    smp_cpu()->intena = false;
    sched_finish_first_switch();
    struct process *p = proc_current();
    if (p->tracer) {
        signal_deliver(p->initial_tf); // A new tracee stops before its first instruction
    }
    trap_return(p->initial_tf);
}

struct process *proc_find_locked(int tgid)
{
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->tgid == tgid && p->group && tgid > 0) {
            return p;
        }
    }
    return NULL;
}

struct process *proc_find_thread_locked(const struct proc_group *g, int tid)
{
    for_each_proc(p) {
        if (p->group == g && p->pid == tid && p->state != PROC_UNUSED && p->state != PROC_EXITED &&
            p->state != PROC_ZOMBIE_THREAD) {
            return p;
        }
    }
    return NULL;
}

// Free the slot of a thread or fully exited process that no longer runs on any hart.
// Released threads, linked by next_proc, waiting to be freed
static struct process *released;

static void release_slot_locked(struct process *p)
{
    struct proc_group *g = p->group;
    signal_discard_locked(&p->pending, ~0UL);
    if (p->prev_proc) {
        p->prev_proc->next_proc = p->next_proc;
    } else {
        proc_list = p->next_proc;
    }
    if (p->next_proc) {
        p->next_proc->prev_proc = p->prev_proc;
    } else {
        proc_list_tail = p->prev_proc;
    }
    proc_count--;
    if (--g->refcount == 0) {
        signal_discard_locked(&g->pending, ~0UL);
    } else {
        p->group = NULL; // Others still use it
    }
    // Freed by proc_free_released(), without proc_lock: the heap lock is often busy
    struct process *head = __atomic_load_n(&released, __ATOMIC_RELAXED);
    do {
        p->next_proc = head;
    } while (!__atomic_compare_exchange_n(&released, &head, p, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

void proc_free_released(void)
{
    struct process *p = __atomic_exchange_n(&released, NULL, __ATOMIC_ACQUIRE);
    while (p) {
        struct process *next = p->next_proc;
        struct proc_group *g = p->group;
        arch_vec_free(p->vec);
        free_pages(p->kstack, PROC_KSTACK_PAGES);
        kfree(p);
        if (g) {
            fd_table_free(g);
            kfree(g->cmdline);
            kfree(g->exe_path);
            kfree(g);
        }
        p = next;
    }
}

// Release exited threads, and exited processes nobody will wait for. A context that is still
// current on some hart has not left its kernel stack yet and must be skipped.
bool proc_reap_wanted;

void proc_reap_locked(void)
{
    if (!proc_reap_wanted) {
        return;
    }
    proc_reap_wanted = false;
    for (struct process *p = proc_list, *next; p; p = next) {
        next = p->next_proc;
        if (p->state != PROC_ZOMBIE_THREAD &&
            !(p->state == PROC_EXITED && p->auto_reap && p->group->dead)) {
            continue;
        }
        bool current = false;
        for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
            current = current || smp_cpu_by_id(h)->current == p;
        }
        if (__atomic_load_n(&p->on_cpu, __ATOMIC_ACQUIRE)) {
            current = true; // Its hart is still switching away from it
        }
        if (!current) {
            release_slot_locked(p);
        } else {
            proc_reap_wanted = true; // Still on its kernel stack: next time
        }
    }
}

// Keep the getrusage() counts of an address space the process leaves.
static void retire_mm_stats(struct proc_group *g, const struct mm *mm)
{
    uint64_t minflt, peak;
    mm_fault_stats(mm, &minflt, &peak);
    g->minflt += minflt;
    g->maxrss_pages = peak > g->maxrss_pages ? peak : g->maxrss_pages;
}

// Add `p`, zeroed and allocated before taking proc_lock (the heap lock is busy enough that
// waiting for it here stalled every scheduler), to the process list. The caller frees it if
// this fails.
static struct process *alloc_slot_locked(struct process *p)
{
    proc_reap_locked();
    if (!p || proc_count >= PROC_MAX) {
        return NULL;
    }
    // Oldest first, as the slots of the former table were: signal delivery prefers earlier
    // threads, so a process signal reaches the main thread when it can take it.
    p->prev_proc = proc_list_tail;
    if (proc_list_tail) {
        proc_list_tail->next_proc = p;
    } else {
        proc_list = p;
    }
    proc_list_tail = p;
    proc_count++;
    return p;
}

void proc_init(void)
{
    uint64_t h = smp_boot_hartid();
    struct cpu *c = smp_cpu_by_id(h);
    struct process *idle = &idle_procs[h];
    idle->pid = 0;
    idle->tgid = 0;
    idle->state = PROC_RUNNING;
    idle->root_pt = vmm_kernel_root();
    c->idle = idle;
    c->current = idle;
}

void proc_init_secondary(uint64_t hartid)
{
    spin_lock(&proc_lock);
    struct cpu *c = smp_cpu_by_id(hartid);
    struct process *idle = &idle_procs[hartid];
    memset(idle, 0, sizeof(*idle));
    idle->pid = 0;
    idle->tgid = 0;
    idle->state = PROC_RUNNING;
    idle->root_pt = vmm_kernel_root();
    c->idle = idle;
    c->current = idle;
    spin_unlock(&proc_lock);
}

struct process *proc_current(void)
{
    return smp_cpu()->current;
}

// Make room in the descriptor table for `fd`. Called with g->lock held.
static bool fd_reserve_locked(struct proc_group *g, int fd)
{
    if (fd < g->fd_cap) {
        return true;
    }
    int cap = g->fd_cap ? g->fd_cap : PROC_FDS_INITIAL;
    while (cap <= fd) {
        cap *= 2;
    }
    if (fd >= PROC_MAX_FDS) {
        return false;
    }
    cap = cap > PROC_MAX_FDS ? PROC_MAX_FDS : cap;
    struct file **fds = kzalloc((size_t)cap * sizeof(*fds));
    uint8_t *flags = kzalloc((size_t)cap);
    if (!fds || !flags) {
        kfree(fds);
        kfree(flags);
        return false;
    }
    if (g->fd_cap) {
        memcpy(fds, g->fds, (size_t)g->fd_cap * sizeof(*fds));
        memcpy(flags, g->fd_flags, (size_t)g->fd_cap);
    }
    kfree(g->fds);
    kfree(g->fd_flags);
    g->fds = fds;
    g->fd_flags = flags;
    g->fd_cap = cap;
    return true;
}

// The lowest free descriptor at or above `min`, below the soft limit, with room made for it.
// Returns -EMFILE if there is none. Called with g->lock held.
static int fd_find_free_locked(struct proc_group *g, int min)
{
    int limit = (int)g->nofile_cur;
    for (int fd = min; fd < limit; fd++) {
        if (fd >= g->fd_cap) {
            return fd_reserve_locked(g, fd) ? fd : -EMFILE;
        }
        if (!g->fds[fd]) {
            return fd;
        }
    }
    return -EMFILE;
}

static struct file *fd_slot_locked(const struct proc_group *g, int fd)
{
    return fd >= 0 && fd < g->fd_cap ? g->fds[fd] : NULL;
}

// A new group's descriptor table: empty, with the given limits.
static void fd_table_init(struct proc_group *g, int cap, uint64_t cur, uint64_t max)
{
    g->nofile_cur = cur;
    g->nofile_max = max;
    if (!fd_reserve_locked(g, cap - 1)) {
        PANIC("fd_table_init: out of memory");
    }
}

static void fd_table_free(struct proc_group *g)
{
    kfree(g->fds);
    kfree(g->fd_flags);
    g->fds = NULL;
    g->fd_flags = NULL;
    g->fd_cap = 0;
}

int proc_nofile_limit(const uint64_t *new_lim, uint64_t *old_lim)
{
    struct proc_group *g = proc_current()->group;
    spin_lock(&g->lock);
    if (old_lim) {
        old_lim[0] = g->nofile_cur;
        old_lim[1] = g->nofile_max;
    }
    if (new_lim) {
        if (new_lim[0] > new_lim[1] || new_lim[1] > PROC_MAX_FDS) {
            spin_unlock(&g->lock);
            return new_lim[0] > new_lim[1] ? -EINVAL : -EPERM;
        }
        if (new_lim[1] > g->nofile_max && g->euid != 0) {
            spin_unlock(&g->lock);
            return -EPERM;
        }
        g->nofile_cur = new_lim[0];
        g->nofile_max = new_lim[1];
    }
    spin_unlock(&g->lock);
    return 0;
}

// The limits a process starts with when nothing passes them on, as on Linux
static void rlimit_defaults(struct proc_group *g)
{
    for (int r = 0; r < PROC_RLIMITS; r++) {
        g->rlim[r][0] = g->rlim[r][1] = PROC_RLIM_INFINITY;
    }
    g->rlim[RLIMIT_STACK][0] = USER_STACK_SIZE;
    g->rlim[RLIMIT_CORE][0] = 0; // There are no core dumps
    g->rlim[RLIMIT_NPROC][0] = g->rlim[RLIMIT_NPROC][1] = PROC_MAX;
    g->rlim[RLIMIT_MEMLOCK][0] = g->rlim[RLIMIT_MEMLOCK][1] = 8UL * 1024 * 1024;
    g->rlim[RLIMIT_SIGPENDING][0] = g->rlim[RLIMIT_SIGPENDING][1] = SIGQUEUE_MAX;
    g->rlim[RLIMIT_MSGQUEUE][0] = g->rlim[RLIMIT_MSGQUEUE][1] = 819200;
    g->rlim[13][0] = g->rlim[13][1] = 0; // RLIMIT_NICE
    g->rlim[14][0] = g->rlim[14][1] = 0; // RLIMIT_RTPRIO
}

int proc_rlimit(struct proc_group *g, int resource, const uint64_t *new_lim, uint64_t *old_lim)
{
    if (resource < 0 || resource >= PROC_RLIMITS) {
        return -EINVAL;
    }
    spin_lock(&g->lock);
    if (old_lim) {
        old_lim[0] = g->rlim[resource][0];
        old_lim[1] = g->rlim[resource][1];
    }
    int err = 0;
    if (new_lim) {
        if (new_lim[0] > new_lim[1]) {
            err = -EINVAL;
        } else if (new_lim[1] > g->rlim[resource][1] && g->euid != 0) {
            err = -EPERM;
        } else {
            g->rlim[resource][0] = new_lim[0];
            g->rlim[resource][1] = new_lim[1];
            if (resource == RLIMIT_CPU) {
                g->xcpu_next = 0;
            }
        }
    }
    spin_unlock(&g->lock);
    return err;
}

uint64_t proc_rlimit_cur(const struct proc_group *g, int resource)
{
    return __atomic_load_n(&g->rlim[resource][0], __ATOMIC_RELAXED);
}

void proc_cpu_limit_check(void)
{
    struct process *p = proc_current();
    struct proc_group *g = p ? p->group : NULL;
    if (!g) {
        return;
    }
    uint64_t soft = __atomic_load_n(&g->rlim[RLIMIT_CPU][0], __ATOMIC_RELAXED);
    if (soft == PROC_RLIM_INFINITY) {
        return;
    }
    uint64_t hard = __atomic_load_n(&g->rlim[RLIMIT_CPU][1], __ATOMIC_RELAXED);
    uint64_t ticks = __atomic_load_n(&g->utime, __ATOMIC_RELAXED) + __atomic_load_n(&g->stime, __ATOMIC_RELAXED);
    uint64_t secs = arch_ticks_to_ns(ticks) / 1000000000UL;
    if (secs < soft && secs < hard) {
        return;
    }
    struct ksiginfo info = {.code = SI_KERNEL};
    spin_lock(&proc_lock);
    if (secs >= hard) {
        signal_send_group_locked(g, SIGKILL, &info);
    } else if (secs >= g->xcpu_next) {
        g->xcpu_next = secs + 1;
        signal_send_group_locked(g, SIGXCPU, &info);
    }
    spin_unlock(&proc_lock);
}

// RLIMIT_NPROC: whether a process of real user `uid`, with limit `lim`, may make one more task.
// Root is exempt, as on Linux. Called with proc_lock held.
static bool nproc_ok_locked(const struct proc_group *g)
{
    uint64_t lim = g->rlim[RLIMIT_NPROC][0];
    if (lim >= PROC_MAX || g->uid == 0 || g->euid == 0) {
        return true;
    }
    uint64_t n = 0;
    for (struct process *q = proc_list; q; q = q->next_proc) {
        if (q->group && q->group->uid == g->uid && q->state != PROC_UNUSED &&
            q->state != PROC_EXITED && q->state != PROC_ZOMBIE_THREAD && ++n >= lim) {
            return false;
        }
    }
    return true;
}

int proc_fd_alloc_flags(struct process *p, struct file *f, uint8_t fd_flags)
{
    if (!p || !p->group) {
        return -EBADF;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    int fd = fd_find_free_locked(g, 0);
    if (fd >= 0) {
        g->fds[fd] = f;
        g->fd_flags[fd] = fd_flags;
    }
    spin_unlock(&g->lock);
    return fd;
}

bool proc_fd_available(struct process *p)
{
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    int limit = (int)g->nofile_cur;
    bool found = limit > g->fd_cap;
    for (int fd = 0; fd < g->fd_cap && fd < limit && !found; fd++) {
        found = g->fds[fd] == NULL;
    }
    spin_unlock(&g->lock);
    return found;
}

int proc_fd_alloc(struct process *p, struct file *f)
{
    return proc_fd_alloc_flags(p, f, 0);
}

struct file *proc_fd_ref(int fd)
{
    struct proc_group *g = proc_current()->group;
    if (!g || fd < 0) {
        return NULL;
    }
    spin_lock(&g->lock);
    struct file *f = vfs_dup(fd_slot_locked(g, fd));
    spin_unlock(&g->lock);
    return f;
}

bool proc_fd_is_open(int fd)
{
    struct proc_group *g = proc_current()->group;
    if (!g) {
        return false;
    }
    spin_lock(&g->lock);
    bool open = fd_slot_locked(g, fd) != NULL;
    spin_unlock(&g->lock);
    return open;
}

struct file *proc_fd_get(struct process *p, int fd)
{
    struct file *f = proc_fd_ref(fd);
    if (f) {
        if (p->nheld == (int)(sizeof(p->held) / sizeof(p->held[0]))) {
            PANIC("proc_fd_get: too many descriptors held by one syscall");
        }
        p->held[p->nheld++] = f;
    }
    return f;
}

void proc_release_held(void)
{
    struct process *p = proc_current();
    while (p->nheld > 0) {
        vfs_close(p->held[--p->nheld]);
    }
}

int proc_fd_get_flags(struct process *p, int fd)
{
    if (!p || !p->group) {
        return -EBADF;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    int ret = fd_slot_locked(g, fd) ? (int)g->fd_flags[fd] : -EBADF;
    spin_unlock(&g->lock);
    return ret;
}

int proc_fd_set_flags(struct process *p, int fd, uint8_t fd_flags)
{
    if (!p || !p->group) {
        return -EBADF;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    if (!fd_slot_locked(g, fd)) {
        spin_unlock(&g->lock);
        return -EBADF;
    }
    g->fd_flags[fd] = fd_flags & FD_CLOEXEC;
    spin_unlock(&g->lock);
    return 0;
}

int proc_fd_close(struct process *p, int fd)
{
    if (!p || !p->group) {
        return -EBADF;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    struct file *f = fd_slot_locked(g, fd);
    if (!f) {
        spin_unlock(&g->lock);
        return -EBADF;
    }
    g->fds[fd] = NULL;
    g->fd_flags[fd] = 0;
    spin_unlock(&g->lock);
    if (f->vnode->locks) {
        lock_release_process(f->vnode, g);
    }
    vfs_close(f);
    return 0;
}

int proc_fd_dup_min(struct process *p, int oldfd, int min_fd, bool cloexec)
{
    if (!p || !p->group || min_fd < 0) {
        return -EINVAL;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    struct file *f = fd_slot_locked(g, oldfd);
    if (!f) {
        spin_unlock(&g->lock);
        return -EBADF;
    }
    if ((uint64_t)min_fd >= g->nofile_cur) {
        spin_unlock(&g->lock);
        return -EINVAL;
    }
    int fd = fd_find_free_locked(g, min_fd);
    if (fd >= 0) {
        // Growing the table may have moved it, but not the file.
        g->fds[fd] = vfs_dup(f);
        g->fd_flags[fd] = cloexec ? FD_CLOEXEC : 0;
    }
    spin_unlock(&g->lock);
    return fd;
}

int proc_fd_dup(struct process *p, int oldfd)
{
    return proc_fd_dup_min(p, oldfd, 0, false);
}

int proc_fd_dup3(struct process *p, int oldfd, int newfd, bool cloexec)
{
    struct proc_group *g = p->group;
    if (newfd < 0 || (uint64_t)newfd >= g->nofile_cur || !proc_fd_is_open(oldfd)) {
        return -EBADF;
    }
    if (oldfd == newfd) {
        return newfd;
    }
    struct file *f = proc_fd_ref(oldfd);
    if (!f) {
        return -EBADF;
    }
    spin_lock(&g->lock);
    if (!fd_reserve_locked(g, newfd)) {
        spin_unlock(&g->lock);
        vfs_close(f);
        return -EMFILE;
    }
    struct file *prev = g->fds[newfd];
    g->fds[newfd] = f;
    g->fd_flags[newfd] = cloexec ? FD_CLOEXEC : 0;
    spin_unlock(&g->lock);
    if (prev) {
        if (prev->vnode->locks) {
            lock_release_process(prev->vnode, g);
        }
        vfs_close(prev);
    }
    return newfd;
}

int proc_fd_dup2(struct process *p, int oldfd, int newfd)
{
    return proc_fd_dup3(p, oldfd, newfd, false);
}

static void proc_init_stdio(struct proc_group *g)
{
    struct process *cur = proc_current();
    if (cur && cur->pid > 0 && cur->group) {
        struct file *fallback = NULL;
        for (int fd = 0; fd < 3; fd++) {
            if (cur->group->fds[fd]) {
                g->fds[fd] = vfs_dup(cur->group->fds[fd]);
            } else {
                if (!fallback) {
                    int err = vfs_openat(NULL, "/dev/console", O_RDWR | O_NOCTTY, 0, &fallback);
                    if (!fallback) {
                        PANIC("proc_init_stdio: failed to open /dev/console (err=%d)", err);
                    }
                    g->fds[fd] = fallback;
                } else {
                    g->fds[fd] = vfs_dup(fallback);
                }
            }
        }
        return;
    }

    struct file *console = NULL;
    int err = vfs_openat(NULL, "/dev/console", O_RDWR | O_NOCTTY, 0, &console);
    if (!console) {
        PANIC("proc_init_stdio: failed to open /dev/console (err=%d)", err);
    }
    g->fds[0] = console;
    g->fds[1] = vfs_dup(console);
    g->fds[2] = vfs_dup(console);
}

// ELF auxiliary vector types (Linux ABI)
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_BASE   7
#define AT_FLAGS  8
#define AT_ENTRY  9
#define AT_HWCAP  16
#define AT_CLKTCK 17
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_EXECFN 31

#define ADDR_NO_RANDOMIZE 0x0040000
#define PIE_BASE          0x00400000UL // Where position-independent executables go without ASLR

// Release a process that was never started.
static void discard_group(struct proc_group *g)
{
    for (int fd = 0; fd < g->fd_cap; fd++) {
        vfs_close(g->fds[fd]);
    }
    fd_table_free(g);
    vnode_put(g->cwd);
    vnode_put(g->root);
    ipc_drop_attachments(g);
    if (g->mm) {
        mm_destroy(g->mm);
    }
    kfree(g->cmdline);
    kfree(g->exe_path);
    kfree(g);
}

struct cred_ids {
    uint32_t uid, euid, gid, egid;
};

// Create the stack of a new program with its arguments, environment, and auxiliary vector.
// Returns the initial stack pointer, or 0 when out of memory.
static vaddr_t setup_user_stack(struct mm *mm, int argc, const char *const *argv,
                                int envc, const char *const *envp,
                                const struct elf64_load_info *info, vaddr_t interp_base,
                                const struct cred_ids *ids, vaddr_t stack_offset,
                                uint64_t *auxv_out, uint16_t *auxv_words)
{
    if (mm_map_program(mm, USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP, PROT_READ | PROT_WRITE,
                       NULL, 0, USER_STACK_TOP) != 0) {
        return 0;
    }
    vaddr_t sp = USER_STACK_TOP - stack_offset;
    bool ok = true;

    uint8_t rand_bytes[16];
    random_bytes(rand_bytes, sizeof(rand_bytes));
    sp -= sizeof(rand_bytes);
    vaddr_t random_va = sp;
    ok = ok && mm_write(mm, random_va, rand_bytes, sizeof(rand_bytes));

    if (envc < 0 || !envp) {
        envc = 0;
    }

    vaddr_t *envp_vas = (vaddr_t *)kmalloc(sizeof(vaddr_t) * ((size_t)envc + 1));
    if (!envp_vas) {
        return 0;
    }

    for (int i = envc - 1; i >= 0; i--) {
        const char *env = envp[i] ? envp[i] : "";
        size_t len = 0;
        while (env[len]) {
            len++;
        }
        len++;
        sp -= len;
        envp_vas[i] = sp;
        ok = ok && mm_write(mm, sp, env, len);
    }

    if (argc <= 0 || !argv) {
        static const char *default_argv[1] = {"/bin/init"};
        argc = 1;
        argv = default_argv;
    }
    vaddr_t *argv_vas = (vaddr_t *)kmalloc(sizeof(vaddr_t) * (size_t)argc);
    if (!argv_vas) {
        kfree(envp_vas);
        return 0;
    }

    for (int i = argc - 1; i >= 0; i--) {
        const char *arg = argv[i] ? argv[i] : "";
        size_t len = 0;
        while (arg[len]) {
            len++;
        }
        len++;
        sp -= len;
        argv_vas[i] = sp;
        ok = ok && mm_write(mm, sp, arg, len);
    }

    size_t max_slots = (size_t)argc + (size_t)envc + 48; // argc, both lists with their NULLs, and 17 auxv pairs
    uint64_t *frame = (uint64_t *)kmalloc(max_slots * sizeof(uint64_t));
    if (!frame) {
        kfree(argv_vas);
        kfree(envp_vas);
        return 0;
    }
    int idx = 0;
    frame[idx++] = (uint64_t)argc;
    for (int i = 0; i < argc; i++) {
        frame[idx++] = argv_vas[i];
    }
    frame[idx++] = 0;
    for (int i = 0; i < envc; i++) {
        frame[idx++] = envp_vas[i];
    }
    frame[idx++] = 0;
    frame[idx++] = AT_PHDR;
    frame[idx++] = info->phdr_va;
    frame[idx++] = AT_PHENT;
    frame[idx++] = info->phent;
    frame[idx++] = AT_PHNUM;
    frame[idx++] = info->phnum;
    frame[idx++] = AT_PAGESZ;
    frame[idx++] = PAGE_SIZE;
    frame[idx++] = AT_BASE;
    frame[idx++] = interp_base;
    frame[idx++] = AT_FLAGS;
    frame[idx++] = 0;
    frame[idx++] = AT_ENTRY;
    frame[idx++] = info->entry;
    frame[idx++] = AT_HWCAP;
    frame[idx++] = ARCH_HWCAP;
    frame[idx++] = AT_CLKTCK;
    frame[idx++] = 100;
    frame[idx++] = AT_EXECFN;
    frame[idx++] = argv_vas[0];
    const uint64_t id_aux[][2] = {
        {AT_UID, ids->uid},
        {AT_EUID, ids->euid},
        {AT_GID, ids->gid},
        {AT_EGID, ids->egid},
        {AT_SECURE, ids->uid != ids->euid || ids->gid != ids->egid},
    };
    for (size_t i = 0; i < sizeof(id_aux) / sizeof(id_aux[0]); i++) {
        frame[idx++] = id_aux[i][0];
        frame[idx++] = id_aux[i][1];
    }
    frame[idx++] = AT_RANDOM;
    frame[idx++] = random_va;
    frame[idx++] = AT_NULL;
    frame[idx++] = 0;
    *auxv_words = 0;
    for (int i = argc + envc + 3; i < idx && *auxv_words < PROC_AUXV_WORDS; i++) {
        auxv_out[(*auxv_words)++] = frame[i];
    }

    size_t frame_bytes = (size_t)idx * sizeof(uint64_t);
    sp = (sp - frame_bytes) & ~15UL;
    ok = ok && mm_write(mm, sp, frame, frame_bytes);

    kfree(frame);
    kfree(argv_vas);
    kfree(envp_vas);
    return ok ? sp : 0;
}

// Record what the process runs, for /proc. Takes ownership of `exe_path`.
static void set_program(struct proc_group *g, const char *path, char *exe_path, int argc,
                        const char *const *argv)
{
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p[1]) {
            base = p + 1;
        }
    }
    char *cmdline = (char *)kmalloc(PROC_CMDLINE_MAX);
    size_t len = 0;
    for (int i = 0; i < argc; i++) {
        const char *s = argv[i];
        do {
            if (len < PROC_CMDLINE_MAX) {
                cmdline[len++] = *s;
            }
        } while (*s++);
    }
    spin_lock(&proc_lock);
    size_t n = 0;
    while (base[n] && n + 1 < sizeof(g->comm)) {
        g->comm[n] = base[n];
        n++;
    }
    g->comm[n] = '\0';
    trace_name(proc_current());
    char *old_cmdline = g->cmdline;
    char *old_path = g->exe_path;
    g->cmdline = cmdline;
    g->cmdline_len = len;
    g->exe_path = exe_path;
    spin_unlock(&proc_lock);
    kfree(old_cmdline);
    kfree(old_path);
}

// Copy the working directory, umask, and credentials to a child process.
static void inherit_identity(struct proc_group *child, struct proc_group *parent)
{
    spin_lock(&parent->lock);
    child->cwd = parent->cwd ? vnode_get(parent->cwd) : NULL;
    child->root = parent->root ? vnode_get(parent->root) : NULL;
    child->umask = parent->umask;
    child->uid = parent->uid;
    child->euid = parent->euid;
    child->suid = parent->suid;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->sgid = parent->sgid;
    child->ngroups = parent->ngroups;
    memcpy(child->groups, parent->groups, sizeof(child->groups));
    memcpy(child->rlim, parent->rlim, sizeof(child->rlim));
    spin_unlock(&parent->lock);
}

struct program {
    struct mm *mm;
    vaddr_t entry;
    vaddr_t sp;
    uint64_t auxv[PROC_AUXV_WORDS]; // For /proc/PID/auxv
    uint16_t auxv_words;
};

// Map the dynamic linker `path` into `mm` at a free place of the mmap region. Sets `*base` and
// `*entry` to where it went and where it starts.
static int load_interp(struct mm *mm, const char *path, vaddr_t *base, vaddr_t *entry)
{
    uint8_t *header = (uint8_t *)kmalloc(PAGE_SIZE);
    size_t header_len = 0;
    struct vnode *vn = NULL;
    char *real_path = NULL;
    int err = vfs_open_program(path, header, &header_len, &vn, &real_path);
    if (err == 0) {
        struct elf64_load_info info;
        err = elf64_inspect(vn, header, header_len, &info);
        if (err == 0 && (info.type != ET_DYN || info.interp[0])) {
            err = -ELIBBAD;
        }
        vaddr_t at = err == 0 ? mm_find_gap(mm, info.hi - info.lo) : 0;
        if (err == 0 && at == 0) {
            err = -ENOMEM;
        }
        if (err == 0) {
            err = elf64_map(mm, vn, header, at - info.lo, &info);
            *base = info.bias;
            *entry = info.entry;
        }
        vnode_put(vn);
        kfree(real_path);
    }
    kfree(header);
    return err == -ENOENT ? -ENOENT : err;
}

#define PIE_SLOTS    (1UL << 18)                // Pages a position-independent program may move by
#define PIE_HEAP_ROOM ((1UL << 13) * PAGE_SIZE + (128UL << 20)) // The heap's random start, and room to grow

// The page a position-independent program starts at, counted from PIE_BASE: the whole program, and
// room for its heap, must stay below USER_BRK_LIMIT, where the brk region ends and mmap's begins.
static uint64_t pie_slot(const struct elf64_load_info *info, uint64_t r)
{
    uint64_t span = info->hi - info->lo;
    uint64_t room = USER_BRK_LIMIT - PIE_BASE;
    if (span + PIE_HEAP_ROOM >= room) {
        return 0;
    }
    uint64_t slots = (room - span - PIE_HEAP_ROOM) / PAGE_SIZE;
    if (slots > PIE_SLOTS) {
        slots = PIE_SLOTS;
    }
    return r % slots;
}

// Build the address space of a program without affecting the caller. Unless `randomize` is false,
// the stack, the mmap region, the heap, and position-independent programs go to random places.
static int load_program(struct program *prog, struct vnode *vn, const uint8_t *header, size_t header_len,
                        int argc, const char *const *argv, int envc, const char *const *envp,
                        const struct cred_ids *ids, bool randomize)
{
    struct elf64_load_info info;
    int err = elf64_inspect(vn, header, header_len, &info);
    if (err != 0) {
        return err;
    }
    prog->mm = mm_create();
    if (!prog->mm) {
        return -ENOMEM;
    }
    uint64_t r[4] = {0};
    if (randomize) {
        random_bytes(r, sizeof(r));
    }
    // Up to 18 bits for the program (1 GiB), 22 for mmap (16 GiB), 13 for the heap (32 MiB), and up
    // to 64 KiB of the stack in 16-byte steps.
    vaddr_t bias = info.type == ET_DYN ? PIE_BASE + pie_slot(&info, r[0]) * PAGE_SIZE - info.lo : 0;
    mm_set_mmap_base(prog->mm, USER_MMAP_BASE + (r[1] % (1UL << 22)) * PAGE_SIZE);
    err = elf64_map(prog->mm, vn, header, bias, &info);
    vaddr_t interp_base = 0;
    prog->entry = info.entry;
    if (err == 0 && info.interp[0]) {
        err = load_interp(prog->mm, info.interp, &interp_base, &prog->entry);
    }
    if (err == 0) {
        mm_set_brk(prog->mm, info.brk_base + (r[2] % (1UL << 13)) * PAGE_SIZE);
        prog->sp = setup_user_stack(prog->mm, argc, argv, envc, envp, &info, interp_base, ids,
                                    (r[3] % 4096) * 16, prog->auxv, &prog->auxv_words);
        err = prog->sp ? 0 : -ENOMEM;
    }
    if (err != 0) {
        mm_destroy(prog->mm);
    }
    return err;
}

static struct cred_ids group_ids(const struct proc_group *g)
{
    return g ? (struct cred_ids){g->uid, g->euid, g->gid, g->egid} : (struct cred_ids){0};
}

static void enter_program(struct trap_frame *tf, const struct program *prog)
{
    memset(tf, 0, sizeof(*tf));
    arch_user_entry(tf, prog->entry, prog->sp);
}

int proc_spawn_path_env(const char *path, int argc, const char *const *argv,
                        int envc, const char *const *envp)
{
    const char *fallback_argv[1] = {path};
    if (argc <= 0 || !argv) {
        argc = 1;
        argv = fallback_argv;
    }
    struct process *cur = proc_current();
    struct cred_ids ids = group_ids(cur->group);
    struct vnode *vn = NULL;
    char *exe_path = NULL;
    size_t header_len = 0;
    uint8_t *header = (uint8_t *)kmalloc(PAGE_SIZE);
    struct program prog;
    int err = vfs_open_program(path, header, &header_len, &vn, &exe_path);
    if (err == 0) {
        bool randomize = !cur->group || !(cur->group->personality & ADDR_NO_RANDOMIZE);
        err = load_program(&prog, vn, header, header_len, argc, argv, envc, envp, &ids, randomize);
        vnode_put(vn);
        if (err != 0) {
            kfree(exe_path);
        }
    }
    kfree(header);
    if (err != 0) {
        return err;
    }

    struct proc_group *g = (struct proc_group *)kzalloc(sizeof(struct proc_group));
    spin_init(&g->lock, "proc_group");
    fd_table_init(g, PROC_FDS_INITIAL, PROC_NOFILE_SOFT, PROC_MAX_FDS);
    rlimit_defaults(g);
    g->refcount = 1;
    g->live = 1;
    g->umask = 0022;
    g->start_tick = timer_ticks();
    g->mm = prog.mm;
    memcpy(g->auxv, prog.auxv, sizeof(g->auxv));
    g->auxv_words = prog.auxv_words;
    set_program(g, path, exe_path, argc, argv);
    if (cur->group) {
        inherit_identity(g, cur->group);
    }
    proc_init_stdio(g);

    proc_free_released();
    paddr_t kstack = alloc_pages_try(PROC_KSTACK_PAGES);
    struct process *fresh = kzalloc(sizeof(*fresh));
    spin_lock(&proc_lock);
    struct process *p = kstack ? alloc_slot_locked(fresh) : NULL;
    if (!p) {
        spin_unlock(&proc_lock);
        kfree(fresh);
        if (kstack) {
            free_pages(kstack, PROC_KSTACK_PAGES);
        }
        discard_group(g);
        return -EAGAIN;
    }
    p->pid = ++proc_last_pid;
    p->tgid = p->pid;
    p->parent_pid = cur->tgid;
    p->group = g;
    p->root_pt = mm_root(g->mm);
    p->kstack = kstack;
    p->nice = cur->nice; // A spawned program starts at its parent's nice value and QoS class
    p->qos = p->qos_eff = cur->qos;
    g->tgid = p->tgid;
    g->pgid = (cur->group && cur->group->pgid > 0) ? cur->group->pgid : p->tgid;
    g->sid = (cur->group && cur->group->sid > 0) ? cur->group->sid : p->tgid;

    struct trap_frame *tf = (struct trap_frame *)(p->kstack + PROC_KSTACK_SIZE - sizeof(struct trap_frame));
    enter_program(tf, &prog);
    p->initial_tf = tf;
    arch_context_init(&p->ctx, user_proc_trampoline, (uintptr_t)tf);
    int pid = p->pid;
    sched_wake_locked(p, 0);
    spin_unlock(&proc_lock);
    return pid;
}

int proc_spawn_path(const char *path, int argc, const char *const *argv)
{
    return proc_spawn_path_env(path, argc, argv, 0, NULL);
}

static void copy_program(struct proc_group *child, const struct proc_group *parent)
{
    child->cmdline = (char *)kmalloc(PROC_CMDLINE_MAX);
    child->cmdline_len = parent->cmdline_len;
    memcpy(child->cmdline, parent->cmdline, parent->cmdline_len);
    memcpy(child->comm, parent->comm, sizeof(child->comm));
    size_t len = 0;
    while (parent->exe_path[len]) {
        len++;
    }
    child->exe_path = (char *)kmalloc(len + 1);
    memcpy(child->exe_path, parent->exe_path, len + 1);
}

static int proc_fork_impl(struct trap_frame *parent_tf, uint64_t flags, vaddr_t child_stack,
                          vaddr_t ptid_va, uint64_t tls, vaddr_t ctid_va)
{
    struct process *parent = proc_current();
    struct proc_group *pg = parent->group;
    paddr_t kstack = alloc_pages_try(PROC_KSTACK_PAGES);
    struct mm *mm = kstack ? mm_fork(pg->mm) : NULL;
    if (!mm) {
        if (kstack) {
            free_pages(kstack, PROC_KSTACK_PAGES);
        }
        return -ENOMEM;
    }

    struct proc_group *cg = (struct proc_group *)kzalloc(sizeof(struct proc_group));
    spin_init(&cg->lock, "proc_group");
    cg->refcount = 1;
    cg->live = 1;
    cg->start_tick = timer_ticks();
    cg->mm = mm;
    inherit_identity(cg, pg);
    ipc_fork(cg, pg);
    copy_program(cg, pg);
    spin_lock(&pg->lock);
    cg->pgid = pg->pgid;
    cg->sid = pg->sid;
    cg->no_ctty = pg->no_ctty;
    cg->cap_mode = pg->cap_mode;
    cg->personality = pg->personality;
    memcpy(cg->auxv, pg->auxv, sizeof(cg->auxv));
    cg->auxv_words = pg->auxv_words;
    memcpy(cg->sigactions, pg->sigactions, sizeof(cg->sigactions));
    fd_table_init(cg, pg->fd_cap, pg->nofile_cur, pg->nofile_max);
    for (int fd = 0; fd < pg->fd_cap; fd++) {
        if (pg->fds[fd]) {
            cg->fds[fd] = vfs_dup(pg->fds[fd]);
            cg->fd_flags[fd] = pg->fd_flags[fd];
        }
    }
    spin_unlock(&pg->lock);

    // User memory cannot be accessed under proc_lock, so store the thread IDs first.
    int child_pid = __atomic_add_fetch(&proc_last_pid, 1, __ATOMIC_RELAXED);
    if ((flags & CLONE_PARENT_SETTID) && ptid_va != 0) {
        copy_to_user(parent->root_pt, ptid_va, &child_pid, sizeof(child_pid));
    }
    if ((flags & CLONE_CHILD_SETTID) && ctid_va != 0) {
        mm_write(mm, ctid_va, &child_pid, sizeof(child_pid));
    }

    proc_free_released();
    struct process *fresh = kzalloc(sizeof(*fresh));
    spin_lock(&proc_lock);
    struct process *child = nproc_ok_locked(cg) ? alloc_slot_locked(fresh) : NULL;
    if (!child) {
        spin_unlock(&proc_lock);
        kfree(fresh);
        free_pages(kstack, PROC_KSTACK_PAGES);
        discard_group(cg);
        return -EAGAIN;
    }
    child->pid = child_pid;
    child->tgid = child->pid;
    child->parent_pid = parent->tgid;
    child->group = cg;
    child->root_pt = mm_root(mm);
    child->kstack = kstack;
    child->sig_mask = parent->sig_mask;
    child->cpu_mask = parent->cpu_mask;
    child->policy = parent->policy;
    child->rt_priority = child->rt_base = parent->rt_base; // Not a boost
    child->nice = parent->nice;
    child->qos = child->qos_eff = parent->qos; // Not the overrides
    child->altstack_sp = parent->altstack_sp;
    child->altstack_size = parent->altstack_size;
    cg->tgid = child->tgid;
    if (flags & CLONE_CHILD_CLEARTID) {
        child->clear_child_tid = ctid_va;
    }

    struct trap_frame *tf = (struct trap_frame *)(kstack + PROC_KSTACK_SIZE - sizeof(struct trap_frame));
    *tf = *parent_tf;
    if (child_stack != 0) {
        arch_set_user_sp(tf, child_stack);
    }
    if (flags & CLONE_SETTLS) {
        arch_set_user_tls(tf, tls);
    }
    arch_syscall_set_ret(tf, 0); // Child returns 0 from fork/clone
    child->initial_tf = tf;
    arch_context_init(&child->ctx, user_proc_trampoline, (uintptr_t)tf);
    arch_fp_save(child->fp);
    if (parent->vec) {
        child->vec = arch_vec_alloc();
        if (child->vec) {
            arch_vec_save(child->vec);
        }
    }
    ptrace_attach_child_locked(parent, child, flags);
    trace_name(child);
    sched_wake_locked(child, 0);
    spin_unlock(&proc_lock);
    return child_pid;
}

int proc_clone(struct trap_frame *parent_tf, uint64_t flags, vaddr_t child_stack,
               vaddr_t ptid_va, uint64_t tls, vaddr_t ctid_va)
{
    struct process *parent = proc_current();
    if (!parent || !parent->group) {
        return -EINVAL;
    }
    // vfork()/posix_spawn() children (CLONE_VM without CLONE_THREAD) get a private copy too:
    // they must have their own descriptors, and their execve() must not affect the parent.
    if (!(flags & CLONE_THREAD)) {
        return proc_fork_impl(parent_tf, flags, child_stack, ptid_va, tls, ctid_va);
    }
    if (!(flags & CLONE_VM) || child_stack == 0) {
        return -EINVAL;
    }

    paddr_t kstack = alloc_pages_try(PROC_KSTACK_PAGES);
    if (!kstack) {
        return -EAGAIN;
    }
    int child_tid = __atomic_add_fetch(&proc_last_pid, 1, __ATOMIC_RELAXED);
    if ((flags & CLONE_PARENT_SETTID) && ptid_va != 0) {
        copy_to_user(parent->root_pt, ptid_va, &child_tid, sizeof(child_tid));
    }
    if ((flags & CLONE_CHILD_SETTID) && ctid_va != 0) {
        copy_to_user(parent->root_pt, ctid_va, &child_tid, sizeof(child_tid));
    }

    proc_free_released();
    struct process *fresh = kzalloc(sizeof(*fresh));
    spin_lock(&proc_lock);
    struct process *child = nproc_ok_locked(parent->group) ? alloc_slot_locked(fresh) : NULL;
    if (!child) {
        spin_unlock(&proc_lock);
        kfree(fresh);
        free_pages(kstack, PROC_KSTACK_PAGES);
        return -EAGAIN;
    }

    child->pid = child_tid;
    child->tgid = parent->tgid;
    child->parent_pid = parent->parent_pid;
    child->is_thread = true;
    child->group = parent->group;
    child->group->refcount++;
    child->group->live++;
    child->root_pt = parent->root_pt;
    child->kstack = kstack;
    child->sig_mask = parent->sig_mask;
    child->cpu_mask = parent->cpu_mask;
    child->policy = parent->policy;
    child->rt_priority = child->rt_base = parent->rt_base; // Not a boost
    child->nice = parent->nice;
    child->qos = child->qos_eff = parent->qos; // Not the overrides
    if (flags & CLONE_CHILD_CLEARTID) {
        child->clear_child_tid = ctid_va;
    }

    uintptr_t kstack_top = (uintptr_t)child->kstack + PROC_KSTACK_SIZE;
    struct trap_frame *tf = (struct trap_frame *)(kstack_top - sizeof(struct trap_frame));
    *tf = *parent_tf;
    arch_set_user_sp(tf, child_stack);
    arch_syscall_set_ret(tf, 0);
    if (flags & CLONE_SETTLS) {
        arch_set_user_tls(tf, tls);
    }

    child->initial_tf = tf;
    arch_context_init(&child->ctx, user_proc_trampoline, (uintptr_t)tf);

    arch_fp_save(child->fp);
    if (parent->vec) {
        child->vec = arch_vec_alloc();
        if (child->vec) {
            arch_vec_save(child->vec);
        }
    }
    ptrace_attach_child_locked(parent, child, flags);
    trace_name(child);
    sched_wake_locked(child, 0);
    spin_unlock(&proc_lock);
    return child_tid;
}

// Make every other thread of the process exit, as execve() requires.
static int stop_other_threads(void)
{
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    if (p->is_thread) {
        return -EAGAIN; // Only the main thread can keep the process ID
    }
    spin_lock(&proc_lock);
    g->exec_tid = p->pid;
    for_each_proc(t) {
        if (t != p && t->group == g && t->state == PROC_SLEEPING && t->sleep_intr) {
            sched_wake_locked(t, -EINTR);
        }
    }
    if (g->live > 1) {
        smp_kick_others();
    }
    while (g->live > 1) {
        sched_sleep_locked((uint64_t)(uintptr_t)&g->live, 0, false);
    }
    g->exec_tid = 0;
    spin_unlock(&proc_lock);
    return 0;
}

static int execve_depth(struct trap_frame *tf, const char *path, int argc, const char *const *argv,
                        int envc, const char *const *envp, const char *comm, int depth)
{
    struct vnode *vn = NULL;
    char *exe_path = NULL;
    size_t file_size = 0; // Of the part that was read
    uint8_t *file_buf = (uint8_t *)kmalloc(PAGE_SIZE);
    int err = vfs_open_program(path, file_buf, &file_size, &vn, &exe_path);
    if (err != 0) {
        kfree(file_buf);
        return err;
    }

    // Handle shebang (#!interpreter [optional-arg]) scripts.
    const uint8_t *bytes = file_buf;
    if (file_size >= 2 && bytes[0] == '#' && bytes[1] == '!') {
        char line[256];
        size_t pos = 2;
        while (pos < file_size && (bytes[pos] == ' ' || bytes[pos] == '\t')) {
            pos++;
        }
        size_t l = 0;
        while (pos < file_size && bytes[pos] != '\n' && bytes[pos] != '\r' && l + 1 < sizeof(line)) {
            line[l++] = (char)bytes[pos++];
        }
        while (l > 0 && (line[l - 1] == ' ' || line[l - 1] == '\t')) {
            l--;
        }
        line[l] = '\0';
        kfree(file_buf);
        kfree(exe_path);
        vnode_put(vn);

        if (line[0] == '\0') {
            return -ENOEXEC;
        }
        char *interp = line;
        char *opt_arg = NULL;
        for (size_t i = 0; line[i]; i++) {
            if (line[i] == ' ' || line[i] == '\t') {
                line[i] = '\0';
                size_t j = i + 1;
                while (line[j] == ' ' || line[j] == '\t') {
                    j++;
                }
                if (line[j]) {
                    opt_arg = &line[j];
                }
                break;
            }
        }

        if (depth >= 4) {
            return -ELOOP; // Interpreters that are scripts themselves
        }
        const char **new_argv = (const char **)kmalloc(sizeof(char *) * ((size_t)argc + 3));
        int new_argc = 0;
        new_argv[new_argc++] = interp;
        if (opt_arg) {
            new_argv[new_argc++] = opt_arg;
        }
        new_argv[new_argc++] = path;
        for (int i = 1; i < argc; i++) {
            new_argv[new_argc++] = argv[i];
        }
        int r = execve_depth(tf, interp, new_argc, new_argv, envc, envp,
                             comm ? comm : path, depth + 1);
        kfree(new_argv);
        return r;
    }

    struct process *p = proc_current();
    struct proc_group *g = p->group;
    struct cred_ids ids = group_ids(g);
    ids.euid = (vn->mode & S_ISUID) ? vn->uid : ids.euid;
    ids.egid = (vn->mode & S_ISGID) ? vn->gid : ids.egid;
    struct program prog;
    err = load_program(&prog, vn, file_buf, file_size, argc, argv, envc, envp, &ids,
                       !(g->personality & ADDR_NO_RANDOMIZE));
    kfree(file_buf);
    vnode_put(vn);
    if (err == 0 && (err = stop_other_threads()) != 0) {
        mm_destroy(prog.mm);
    }
    if (err != 0) {
        kfree(exe_path);
        return err;
    }

    // Nothing can fail from here on.
    g->execed = true;
    g->membarrier_registered = 0;
    memcpy(g->auxv, prog.auxv, sizeof(g->auxv));
    g->auxv_words = prog.auxv_words;
    timers_release(g, false);
    g->euid = g->suid = ids.euid;
    g->egid = g->sgid = ids.egid;
    set_program(g, comm ? comm : path, exe_path, argc, argv);

    spin_lock(&g->lock);
    // Close FD_CLOEXEC descriptors.
    for (int fd = 0; fd < g->fd_cap; fd++) {
        if (g->fds[fd] && (g->fd_flags[fd] & FD_CLOEXEC)) {
            struct file *cf = g->fds[fd];
            g->fds[fd] = NULL;
            g->fd_flags[fd] = 0;
            spin_unlock(&g->lock);
            if (cf->vnode->locks) {
                lock_release_process(cf->vnode, g); // Like any other close: POSIX locks go with it
            }
            vfs_close(cf);
            spin_lock(&g->lock);
        }
    }
    // Reset caught signal handlers to SIG_DFL; keep SIG_IGN as required by POSIX.
    for (int s = 1; s < NSIG; s++) {
        if (g->sigactions[s].handler != SIG_DFL && g->sigactions[s].handler != SIG_IGN) {
            g->sigactions[s].handler = SIG_DFL;
            g->sigactions[s].flags = 0;
            g->sigactions[s].mask = 0;
        }
    }
    p->clear_child_tid = 0;
    p->robust_list = 0;
    p->altstack_sp = 0;
    p->altstack_size = 0;
    memset(p->fp, 0, sizeof(p->fp));
    arch_fp_restore(p->fp);
    arch_vec_free(p->vec);
    p->vec = NULL;
    arch_vec_restore(NULL);
    spin_unlock(&g->lock);

    spin_lock(&proc_lock);
    ipc_drop_attachments(g); // Before the mappings go
    struct mm *old_mm = g->mm;
    retire_mm_stats(g, old_mm);
    g->mm = prog.mm;
    p->root_pt = mm_root(prog.mm);
    vmm_switch(p->root_pt);
    spin_unlock(&proc_lock);
    mm_destroy(old_mm);

    enter_program(tf, &prog); // trap_return() fills in the kernel's own registers
    return 0;
}

int proc_execve(struct trap_frame *tf, const char *path, int argc, const char *const *argv,
                int envc, const char *const *envp)
{
    return execve_depth(tf, path, argc, argv, envc, envp, NULL, 0);
}

// True if `p` is a child of the caller selected by a wait4()-style pid argument.
static bool wait_matches(const struct process *p, int target, const struct process *cur)
{
    if (p->state == PROC_UNUSED || p->is_thread || !p->group || p->parent_pid != cur->tgid ||
        p->auto_reap) {
        return false;
    }
    if (target > 0) {
        return p->tgid == target;
    }
    return target == -1 || p->group->pgid == (target == 0 ? cur->group->pgid : -target);
}

// The same for a tracee `p` (NULL for one that has exited) with thread ID `tid`.
static bool tracee_matches(const struct process *p, int tid, int target, const struct process *cur)
{
    if (target > 0 || target == -1) {
        return target == -1 || tid == target;
    }
    return p && p->group->pgid == (target == 0 ? cur->group->pgid : -target);
}

int proc_wait(int target_pid, int options, int *out_wstatus, struct ksiginfo *info)
{
    struct process *cur = proc_current();
    bool interrupted = false;
    spin_lock(&proc_lock);
    for (;;) {
        bool has_child = false;
        // Tracees first: their stops, then the exits they left notices of.
        for_each_proc(p) {
            if (p->tracer != cur->tgid || p->state == PROC_UNUSED || !tracee_matches(p, p->pid, target_pid, cur)) {
                continue;
            }
            has_child = true;
            if (p->ptrace_stopped && p->ptrace_report) {
                int pid = p->pid;
                int status = p->ptrace_status;
                p->ptrace_report = (options & WNOWAIT) != 0;
                spin_unlock(&proc_lock);
                *out_wstatus = status;
                if (info) {
                    *info = (struct ksiginfo){.code = CLD_TRAPPED, .pid = pid, .status = (status >> 8) & 0xff};
                }
                return pid;
            }
        }
        for (struct ptrace_notice **np = &cur->group->notices; *np; np = &(*np)->next) {
            struct ptrace_notice *n = *np;
            if (!tracee_matches(NULL, n->pid, target_pid, cur)) {
                continue;
            }
            int pid = n->pid;
            int status = n->status;
            if (!(options & WNOWAIT)) {
                *np = n->next;
                kfree(n);
            }
            spin_unlock(&proc_lock);
            *out_wstatus = status;
            if (info) {
                bool killed = (status & 0x7f) != 0;
                *info = (struct ksiginfo){.code = killed ? CLD_KILLED : CLD_EXITED, .pid = pid,
                                          .status = killed ? status & 0x7f : (status >> 8) & 0xff};
            }
            return pid;
        }
        for_each_proc(p) {
            if (!wait_matches(p, target_pid, cur)) {
                continue;
            }
            has_child = true;
            struct proc_group *g = p->group;
            int pid = p->tgid;
            int status;
            int code;
            if (p->state == PROC_EXITED && g->dead && (options & WEXITED)) {
                status = g->exit_status;
                code = (status & 0x7f) ? CLD_KILLED : CLD_EXITED;
                if (!(options & WNOWAIT)) {
                    cur->group->cutime += g->utime + g->cutime;
                    cur->group->cstime += g->stime + g->cstime;
                    struct proc_group *pg = cur->group;
                    pg->cminflt += g->minflt + g->cminflt;
                    pg->cnvcsw += g->nvcsw + g->cnvcsw;
                    pg->cnivcsw += g->nivcsw + g->cnivcsw;
                    uint64_t peak = g->maxrss_pages > g->cmaxrss_pages ? g->maxrss_pages : g->cmaxrss_pages;
                    pg->cmaxrss_pages = peak > pg->cmaxrss_pages ? peak : pg->cmaxrss_pages;
                    p->auto_reap = true; // Released once it has left its kernel stack
                    proc_reap_wanted = true;
                    proc_reap_locked();
                }
            } else if (g->stop_report && (options & WUNTRACED)) {
                status = (g->stop_sig << 8) | 0x7f;
                code = CLD_STOPPED;
                g->stop_report = (options & WNOWAIT) != 0;
            } else if (g->cont_report && (options & WCONTINUED)) {
                status = 0xffff;
                code = CLD_CONTINUED;
                g->cont_report = (options & WNOWAIT) != 0;
            } else {
                continue;
            }
            spin_unlock(&proc_lock);
            proc_free_released();
            *out_wstatus = status;
            if (info) {
                *info = (struct ksiginfo){
                    .code = code,
                    .pid = pid,
                    .status = code == CLD_EXITED ? (status >> 8) & 0xff
                            : code == CLD_KILLED ? status & 0x7f
                            : code == CLD_STOPPED ? status >> 8 : SIGCONT,
                };
            }
            return pid;
        }
        int ret = !has_child ? -ECHILD : (options & WNOHANG) ? 0 : interrupted ? -EINTR
                : sched_sleep_locked((uint64_t)(uintptr_t)cur->group, 0, true);
        if (ret == -EINTR && !interrupted) {
            // Look once more first: the signal may be the SIGCHLD of the last child, which is
            // gone if nobody waits for it (SA_NOCLDWAIT), and then the answer is ECHILD.
            interrupted = true;
            continue;
        }
        if (!has_child || (options & WNOHANG) || ret != 0) {
            spin_unlock(&proc_lock);
            return ret == -EINTR ? -ERESTARTSYS : ret;
        }
    }
}

int proc_setpgid(int pid, int pgid)
{
    struct process *cur = proc_current();
    int target = (pid == 0) ? cur->tgid : pid;
    int new_pgid = (pgid == 0) ? target : pgid;
    if (new_pgid < 0) {
        return -EINVAL;
    }

    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->tgid == target && p->group) {
            const struct proc_group *g = p->group;
            int err = p != cur && p->tgid != cur->tgid && p->parent_pid != cur->tgid ? -ESRCH
                    : g->sid != cur->group->sid || g->sid == g->tgid                  ? -EPERM
                    : p->tgid != cur->tgid && g->execed                               ? -EACCES
                                                                                      : 0;
            if (err == 0 && new_pgid != target && !pgrp_in_session_locked(new_pgid, g->sid)) {
                err = -EPERM;
            }
            if (err == 0) {
                p->group->pgid = new_pgid;
            }
            spin_unlock(&proc_lock);
            return err;
        }
    }
    spin_unlock(&proc_lock);
    return -ESRCH;
}

int proc_getpgid(int pid)
{
    struct process *cur = proc_current();
    int target = (pid == 0) ? cur->tgid : pid;

    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->tgid == target && p->group) {
            int pgid = p->group->pgid;
            spin_unlock(&proc_lock);
            return pgid;
        }
    }
    spin_unlock(&proc_lock);
    return -ESRCH;
}

int proc_getsid(int pid)
{
    struct process *cur = proc_current();
    int target = (pid == 0) ? cur->tgid : pid;

    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && !p->is_thread && p->tgid == target && p->group) {
            int sid = p->group->sid;
            spin_unlock(&proc_lock);
            return sid;
        }
    }
    spin_unlock(&proc_lock);
    return -ESRCH;
}

int proc_setsid(void)
{
    struct process *cur = proc_current();
    if (!cur || !cur->group) {
        return -EINVAL;
    }
    if (cur->group->pgid == cur->tgid) {
        return -EPERM;
    }
    spin_lock(&proc_lock);
    cur->group->sid = cur->tgid;
    cur->group->no_ctty = false;
    cur->group->pgid = cur->tgid;
    int sid = cur->group->sid;
    spin_unlock(&proc_lock);
    return sid;
}

// getpriority() and setpriority(). As on Linux, the nice value belongs to each thread:
// PRIO_PROCESS names one thread (0: the caller), PRIO_PGRP and PRIO_USER every thread of the
// processes they match. getpriority() reports the strongest (lowest) nice value among them.
long proc_priority(int which, int who, bool set, int nice)
{
    struct process *cur = proc_current();
    if (which < 0 || which > 2) {
        return -EINVAL;
    }
    nice = nice < -20 ? -20 : nice > 19 ? 19 : nice;
    long ret = -ESRCH;
    spin_lock(&proc_lock);
    for_each_proc(p) {
        struct proc_group *g = p->group;
        if (p->state == PROC_UNUSED || p->state == PROC_EXITED || p->state == PROC_ZOMBIE_THREAD ||
            !g || g->dead) {
            continue;
        }
        bool match = which == 0 ? p->pid == (who ? who : cur->pid)
                   : which == 1 ? g->pgid == (who ? who : cur->group->pgid)
                                : g->uid == (who ? (uint32_t)who : cur->group->uid);
        if (!match) {
            continue;
        }
        if (!set) {
            long prio = 20 - p->nice; // Biased so that valid results are positive
            ret = prio > ret ? prio : ret;
        } else if (cur->group->euid != 0 && (cur->group->euid != g->uid || nice < p->nice)) {
            ret = cur->group->euid != g->uid ? -EPERM : -EACCES;
        } else {
            sched_set_nice_locked(p, nice);
            ret = ret == -ESRCH ? 0 : ret;
        }
    }
    spin_unlock(&proc_lock);
    return ret;
}

uint32_t proc_umask(uint32_t new_mask)
{
    struct process *cur = proc_current();
    if (!cur || !cur->group) {
        return 0022;
    }
    spin_lock(&cur->group->lock);
    uint32_t old = cur->group->umask;
    cur->group->umask = new_mask & 0777U;
    spin_unlock(&cur->group->lock);
    return old;
}

// Hand children to init; those already dead or dying later are reaped automatically.
static void reparent_children_locked(int tgid)
{
    for_each_proc(p) {
        if (p->state == PROC_UNUSED || p->parent_pid != tgid || p->tgid == tgid) {
            continue;
        }
        p->parent_pid = 1;
        if (!p->is_thread) {
            p->orphan = true;
            p->auto_reap = p->auto_reap || (p->state == PROC_EXITED && p->group->dead);
            proc_reap_wanted = proc_reap_wanted || p->auto_reap;
        }
    }
}

struct linux_robust_list_head {
    uint64_t list;
    int64_t futex_offset;
    uint64_t list_op_pending;
};

static void handle_robust_futex_death(struct process *p, vaddr_t entry, int64_t offset)
{
    bool is_pi = (entry & 1UL) != 0;
    vaddr_t uaddr = (entry & ~1UL) + (uint64_t)offset;
    uint32_t val = 0;
    if (!copy_from_user(p->root_pt, &val, uaddr, sizeof(val))) {
        return;
    }
    int err = -EAGAIN;
    while (err == -EAGAIN) { // Other threads may lock or set FUTEX_WAITERS meanwhile
        if ((val & FUTEX_TID_MASK) != (uint32_t)p->pid) {
            return;
        }
        err = user_cmpxchg_u32(p->root_pt, uaddr, &val, (val & FUTEX_WAITERS) | FUTEX_OWNER_DIED);
    }
    if (err != 0) {
        return;
    }
    if (is_pi || (val & FUTEX_WAITERS)) {
        proc_futex_wake(uaddr, 1);
    }
}

static void exit_robust_list(struct process *p)
{
    vaddr_t head_va = p->robust_list;
    p->robust_list = 0;
    if (head_va == 0) {
        return;
    }
    struct linux_robust_list_head head;
    if (!copy_from_user(p->root_pt, &head, head_va, sizeof(head))) {
        return;
    }
    vaddr_t pending = head.list_op_pending;
    vaddr_t entry = head.list;
    for (int count = 0; count < 2048 && entry != 0 && (entry & ~1UL) != head_va; count++) {
        uint64_t next = 0;
        if (!copy_from_user(p->root_pt, &next, entry & ~1UL, sizeof(next))) {
            break;
        }
        if ((entry & ~1UL) != (pending & ~1UL)) {
            handle_robust_futex_death(p, entry, head.futex_offset);
        }
        entry = next;
    }
    if (pending != 0) {
        handle_robust_futex_death(p, pending, head.futex_offset);
    }
}

// Exit the calling thread. The last thread out releases the process's resources.
void proc_exit_thread(int wstatus)
{
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    proc_release_held();
    TRACE(TRACE_EXIT, p->tgid, wstatus, 0);

    exit_robust_list(p);
    kcov_task_exit(p);
    wq_task_exit(p);

    if (p->clear_child_tid != 0) {
        int zero = 0;
        copy_to_user(p->root_pt, p->clear_child_tid, &zero, sizeof(zero));
        proc_futex_wake(p->clear_child_tid, 1);
        p->clear_child_tid = 0;
    p->robust_list = 0;
    }

    spin_lock(&proc_lock);
    if (!p->is_thread && !g->exiting) {
        g->exit_status = wstatus;
    }
    bool last = --g->live == 0;
    sched_wakeup_locked((uint64_t)(uintptr_t)&g->live);
    spin_unlock(&proc_lock);

    if (last) {
        if (g->sid == g->tgid) {
            tty_session_exit(g->sid);
        }
        timers_release(g, true);
        for (int fd = 0; fd < g->fd_cap; fd++) {
            if (g->fds[fd]) {
                struct file *f = g->fds[fd];
                g->fds[fd] = NULL;
                if (f->vnode->locks) {
                    lock_release_process(f->vnode, g);
                }
                vfs_close(f);
            }
        }
        vnode_put(g->cwd);
        g->cwd = NULL;
        vnode_put(g->root);
        g->root = NULL;
        ipc_exit(g);
        spin_lock(&proc_lock);
        struct mm *mm = g->mm;
        retire_mm_stats(g, mm);
        g->mm = NULL;
        p->root_pt = vmm_kernel_root();
        vmm_switch(p->root_pt);
        spin_unlock(&proc_lock);
        mm_destroy(mm);
    }

    spin_lock(&proc_lock);
    p->state = p->is_thread ? PROC_ZOMBIE_THREAD : PROC_EXITED;
    proc_reap_wanted = true;
    if (p->tracer) {
        ptrace_exit_locked(p, p->is_thread || !last ? wstatus : g->exit_status);
    }
    if (last) {
        ptrace_tracer_exit_locked(g);
        signal_mark_stopped_groups_locked(g->sid);
        g->dead = true;
        g->stopped = false;
        reparent_children_locked(p->tgid);
        signal_orphaned_groups_locked();
        int status = g->exit_status;
        bool killed = (status & 0x7f) != 0;
        signal_notify_parent_locked(proc_find_locked(g->tgid), killed ? CLD_KILLED : CLD_EXITED,
                                    killed ? status & 0x7f : (status >> 8) & 0xff);
    }
    sched_switch_locked();
    PANIC("proc_exit_thread: returned after exit");
}

// Terminate every thread of the process. `wstatus` uses the wait4() encoding.
void proc_exit_group(int wstatus)
{
    struct proc_group *g = proc_current()->group;
    spin_lock(&proc_lock);
    if (!g->exiting) {
        g->exiting = true;
        g->exit_status = wstatus;
        for_each_proc(p) {
            if (p->group == g && (p->state == PROC_STOPPED ||
                                  (p->state == PROC_SLEEPING && p->sleep_intr))) {
                sched_wake_locked(p, -EINTR);
            }
        }
        smp_kick_others();
    }
    spin_unlock(&proc_lock);
    proc_exit_thread(wstatus);
}

bool proc_exited(int pid, int *out_wstatus)
{
    spin_lock(&proc_lock);
    struct process *p = proc_find_locked(pid);
    bool dead = !p || p->group->dead;
    if (p && dead) {
        *out_wstatus = p->group->exit_status;
    }
    spin_unlock(&proc_lock);
    return dead;
}

void proc_get_comm(struct process *p, char name[16])
{
    spin_lock(&proc_lock);
    memcpy(name, p->group->comm, sizeof(p->group->comm));
    spin_unlock(&proc_lock);
}

void proc_set_comm(struct process *p, const char name[16])
{
    spin_lock(&proc_lock);
    memcpy(p->group->comm, name, sizeof(p->group->comm));
    p->group->comm[sizeof(p->group->comm) - 1] = '\0';
    trace_name(p);
    spin_unlock(&proc_lock);
}
