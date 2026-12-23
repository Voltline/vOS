// FILE: kernel/proc/proc.c
// Process/thread lifecycle: spawn, fork, execve, wait, exit, FD tables, and process groups

#include "proc_internal.h"
#include "elf.h"
#include "kernel.h"
#include "mm.h"
#include "random.h"
#include "smp.h"
#include "syscall.h"

struct process procs[PROC_MAX];
int proc_last_pid = 0;

static void user_proc_trampoline(void)
{
    // Release proc_lock acquired by the context that switched to us. Interrupts stay
    // disabled until trap_return() enters user mode.
    smp_cpu()->intena = false;
    spin_unlock(&proc_lock);
    trap_return(proc_current()->initial_tf);
}

struct process *proc_find_locked(int tgid)
{
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state != PROC_UNUSED && !p->is_thread && p->tgid == tgid && p->group && tgid > 0) {
            return p;
        }
    }
    return NULL;
}

// Free the slot of a thread or fully exited process that no longer runs on any hart.
static void release_slot_locked(struct process *p)
{
    paddr_t kstack = p->kstack;
    struct proc_group *g = p->group;
    memset(p, 0, sizeof(*p));
    free_pages(kstack, PROC_KSTACK_PAGES);
    if (--g->refcount == 0) {
        kfree(g->cmdline);
        kfree(g->exe_path);
        kfree(g);
    }
}

// Release exited threads, and exited processes nobody will wait for. A context that is still
// current on some hart has not left its kernel stack yet and must be skipped.
void proc_reap_locked(void)
{
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state != PROC_ZOMBIE_THREAD &&
            !(p->state == PROC_EXITED && p->auto_reap && p->group->dead)) {
            continue;
        }
        bool current = false;
        for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
            current = current || smp_cpu_by_id(h)->current == p;
        }
        if (!current) {
            release_slot_locked(p);
        }
    }
}

static struct process *alloc_slot_locked(void)
{
    proc_reap_locked();
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_UNUSED) {
            memset(&procs[i], 0, sizeof(procs[i]));
            return &procs[i];
        }
    }
    return NULL;
}

void proc_init(void)
{
    memset(procs, 0, sizeof(procs));
    uint64_t h = smp_boot_hartid();
    struct cpu *c = smp_cpu_by_id(h);
    struct process *idle = &procs[h];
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
    struct process *idle = &procs[hartid];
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

int proc_fd_alloc_flags(struct process *p, struct file *f, uint8_t fd_flags)
{
    if (!p || !p->group) {
        return -EBADF;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
        if (!g->fds[fd]) {
            g->fds[fd] = f;
            g->fd_flags[fd] = fd_flags;
            spin_unlock(&g->lock);
            return fd;
        }
    }
    spin_unlock(&g->lock);
    return -EMFILE;
}

int proc_fd_alloc(struct process *p, struct file *f)
{
    return proc_fd_alloc_flags(p, f, 0);
}

struct file *proc_fd_ref(int fd)
{
    struct proc_group *g = proc_current()->group;
    if (!g || fd < 0 || fd >= PROC_MAX_FDS) {
        return NULL;
    }
    spin_lock(&g->lock);
    struct file *f = vfs_dup(g->fds[fd]);
    spin_unlock(&g->lock);
    return f;
}

bool proc_fd_is_open(int fd)
{
    struct proc_group *g = proc_current()->group;
    return g && fd >= 0 && fd < PROC_MAX_FDS && g->fds[fd] != NULL;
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
    if (!p || !p->group || fd < 0 || fd >= PROC_MAX_FDS || !p->group->fds[fd]) {
        return -EBADF;
    }
    return (int)p->group->fd_flags[fd];
}

int proc_fd_set_flags(struct process *p, int fd, uint8_t fd_flags)
{
    if (!p || !p->group || fd < 0 || fd >= PROC_MAX_FDS) {
        return -EBADF;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    if (!g->fds[fd]) {
        spin_unlock(&g->lock);
        return -EBADF;
    }
    g->fd_flags[fd] = fd_flags & FD_CLOEXEC;
    spin_unlock(&g->lock);
    return 0;
}

int proc_fd_close(struct process *p, int fd)
{
    if (!p || !p->group || fd < 0 || fd >= PROC_MAX_FDS) {
        return -EBADF;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    struct file *f = g->fds[fd];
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
    if (!p || !p->group || min_fd < 0 || min_fd >= PROC_MAX_FDS) {
        return -EINVAL;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    struct file *f = (oldfd >= 0 && oldfd < PROC_MAX_FDS) ? g->fds[oldfd] : NULL;
    if (!f) {
        spin_unlock(&g->lock);
        return -EBADF;
    }
    for (int fd = min_fd; fd < PROC_MAX_FDS; fd++) {
        if (!g->fds[fd]) {
            g->fds[fd] = vfs_dup(f);
            g->fd_flags[fd] = cloexec ? FD_CLOEXEC : 0;
            spin_unlock(&g->lock);
            return fd;
        }
    }
    spin_unlock(&g->lock);
    return -EMFILE;
}

int proc_fd_dup(struct process *p, int oldfd)
{
    return proc_fd_dup_min(p, oldfd, 0, false);
}

int proc_fd_dup3(struct process *p, int oldfd, int newfd, bool cloexec)
{
    struct proc_group *g = p->group;
    if (newfd < 0 || newfd >= PROC_MAX_FDS || !proc_fd_is_open(oldfd)) {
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
                    int err = vfs_openat(NULL, "/dev/console", O_RDWR, 0, &fallback);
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
    int err = vfs_openat(NULL, "/dev/console", O_RDWR, 0, &console);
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
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_SECURE 23
#define AT_RANDOM 25

static void map_sigreturn_trampoline(paddr_t root_pt)
{
    paddr_t tramp_pa = alloc_page();
    uint32_t *code = (uint32_t *)(uintptr_t)tramp_pa;
    // addi a7, zero, 139 (SYS_rt_sigreturn); ecall
    code[0] = 0x08b00893U;
    code[1] = 0x00000073U;
    vmm_map_page(root_pt, USER_SIGTRAMP_VA, tramp_pa, PTE_R | PTE_X | PTE_U);
}

static vaddr_t setup_user_stack(paddr_t root_pt, int argc, const char *const *argv,
                                int envc, const char *const *envp,
                                const struct elf64_load_info *info)
{
    for (size_t i = 0; i < USER_STACK_PAGES; i++) {
        paddr_t page = alloc_page();
        vaddr_t va = USER_STACK_TOP - USER_STACK_SIZE + i * PAGE_SIZE;
        vmm_map_page(root_pt, va, page, PTE_R | PTE_W | PTE_U);
    }

    map_sigreturn_trampoline(root_pt);

    vaddr_t sp = USER_STACK_TOP;

    uint8_t rand_bytes[16];
    random_bytes(rand_bytes, sizeof(rand_bytes));
    sp -= sizeof(rand_bytes);
    vaddr_t random_va = sp;
    copy_to_user(root_pt, random_va, rand_bytes, sizeof(rand_bytes));

    if (envc < 0 || !envp) {
        envc = 0;
    }

    vaddr_t *envp_vas = (vaddr_t *)kmalloc(sizeof(vaddr_t) * ((size_t)envc + 1));

    for (int i = envc - 1; i >= 0; i--) {
        const char *env = envp[i] ? envp[i] : "";
        size_t len = 0;
        while (env[len]) {
            len++;
        }
        len++;
        sp -= len;
        envp_vas[i] = sp;
        copy_to_user(root_pt, sp, env, len);
    }

    if (argc <= 0 || !argv) {
        static const char *default_argv[1] = {"/bin/init"};
        argc = 1;
        argv = default_argv;
    }
    vaddr_t *argv_vas = (vaddr_t *)kmalloc(sizeof(vaddr_t) * (size_t)argc);

    for (int i = argc - 1; i >= 0; i--) {
        const char *arg = argv[i] ? argv[i] : "";
        size_t len = 0;
        while (arg[len]) {
            len++;
        }
        len++;
        sp -= len;
        argv_vas[i] = sp;
        copy_to_user(root_pt, sp, arg, len);
    }

    size_t max_slots = (size_t)argc + (size_t)envc + 32;
    uint64_t *frame = (uint64_t *)kmalloc(max_slots * sizeof(uint64_t));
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
    const struct proc_group *ids = proc_current()->group;
    const uint64_t id_aux[][2] = {
        {AT_UID, ids ? ids->uid : 0},
        {AT_EUID, ids ? ids->euid : 0},
        {AT_GID, ids ? ids->gid : 0},
        {AT_EGID, ids ? ids->egid : 0},
        {AT_SECURE, ids && (ids->uid != ids->euid || ids->gid != ids->egid)},
    };
    for (size_t i = 0; i < sizeof(id_aux) / sizeof(id_aux[0]); i++) {
        frame[idx++] = id_aux[i][0];
        frame[idx++] = id_aux[i][1];
    }
    frame[idx++] = AT_RANDOM;
    frame[idx++] = random_va;
    frame[idx++] = AT_NULL;
    frame[idx++] = 0;

    size_t frame_bytes = (size_t)idx * sizeof(uint64_t);
    sp = (sp - frame_bytes) & ~15UL;
    copy_to_user(root_pt, sp, frame, frame_bytes);

    kfree(frame);
    kfree(argv_vas);
    kfree(envp_vas);
    return sp;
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
    child->umask = parent->umask;
    child->nice = parent->nice;
    child->uid = parent->uid;
    child->euid = parent->euid;
    child->suid = parent->suid;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->sgid = parent->sgid;
    child->ngroups = parent->ngroups;
    memcpy(child->groups, parent->groups, sizeof(child->groups));
    spin_unlock(&parent->lock);
}

static struct process *spawn_elf(const char *path, char *exe_path, const void *elf_data,
                                 size_t elf_size, int parent_pid, int argc,
                                 const char *const *argv, int envc, const char *const *envp)
{
    if (!elf64_validate(elf_data, elf_size)) {
        kfree(exe_path);
        return NULL;
    }

    struct proc_group *g = (struct proc_group *)kzalloc(sizeof(struct proc_group));
    spin_init(&g->lock, "proc_group");
    g->refcount = 1;
    g->live = 1;
    g->umask = 0022;
    g->start_tick = timer_ticks();
    set_program(g, path, exe_path, argc, argv);
    g->root_pt = vmm_create_user_table();

    struct elf64_load_info info;
    elf64_load(g->root_pt, elf_data, elf_size, &info);
    g->rss_pages = info.pages + USER_STACK_PAGES;
    g->brk_base = info.brk_base;
    g->brk_cur = info.brk_base;
    g->mmap_next = USER_MMAP_BASE;

    struct process *cur = proc_current();
    if (cur->group) {
        inherit_identity(g, cur->group);
    }

    vaddr_t user_sp = setup_user_stack(g->root_pt, argc, argv, envc, envp, &info);
    proc_init_stdio(g);

    paddr_t kstack = alloc_pages(PROC_KSTACK_PAGES);

    spin_lock(&proc_lock);
    struct process *p = alloc_slot_locked();
    if (!p) {
        spin_unlock(&proc_lock);
        free_pages(kstack, PROC_KSTACK_PAGES);
        for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
            if (g->fds[fd]) {
                vfs_close(g->fds[fd]);
            }
        }
        vnode_put(g->cwd);
        vmm_destroy_user_table(g->root_pt);
        kfree(g->cmdline);
        kfree(g->exe_path);
        kfree(g);
        return NULL;
    }

    p->pid = ++proc_last_pid;
    p->tgid = p->pid;
    p->parent_pid = parent_pid;
    p->is_thread = false;
    p->group = g;
    p->root_pt = g->root_pt;
    p->kstack = kstack;
    g->tgid = p->tgid;
    g->pgid = (cur && cur->group && cur->group->pgid > 0) ? cur->group->pgid : p->tgid;
    g->sid = (cur && cur->group && cur->group->sid > 0) ? cur->group->sid : p->tgid;

    uintptr_t kstack_top = (uintptr_t)p->kstack + PROC_KSTACK_SIZE;
    struct trap_frame *tf = (struct trap_frame *)(kstack_top - sizeof(struct trap_frame));
    memset(tf, 0, sizeof(*tf));
    tf->sp = user_sp;
    tf->sepc = info.entry;
    tf->sstatus = SSTATUS_SPIE | SSTATUS_FS_INITIAL;

    p->initial_tf = tf;
    p->ctx.ra = (uint64_t)(uintptr_t)user_proc_trampoline;
    p->ctx.sp = (uint64_t)(uintptr_t)tf;
    sched_wake_locked(p, 0);
    spin_unlock(&proc_lock);

    return p;
}

int proc_spawn_path_env(const char *path, int argc, const char *const *argv,
                        int envc, const char *const *envp)
{
    void *elf_buf = NULL;
    size_t elf_size = 0;
    struct vnode *vn = NULL;
    char *exe_path = NULL;
    int err = vfs_read_exec(path, &elf_buf, &elf_size, &vn, &exe_path);
    if (err != 0) {
        return err;
    }
    vnode_put(vn);

    const char *fallback_argv[1] = {path};
    if (argc <= 0 || !argv) {
        argc = 1;
        argv = fallback_argv;
    }

    struct process *cur = proc_current();
    int parent_pid = cur ? cur->tgid : 0;
    struct process *child = spawn_elf(path, exe_path, elf_buf, elf_size, parent_pid,
                                      argc, argv, envc, envp);
    vfs_free_file_buf(elf_buf, elf_size);

    if (!child) {
        return -ENOEXEC;
    }
    return child->pid;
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
    child->rss_pages = parent->rss_pages;
}

static int proc_fork_impl(struct trap_frame *parent_tf, uint64_t flags, vaddr_t child_stack,
                          vaddr_t ptid_va, uint64_t tls, vaddr_t ctid_va)
{
    struct process *parent = proc_current();
    struct proc_group *pg = parent->group;
    if (!pg) {
        return -EINVAL;
    }

    // Clone user address space and proc_group metadata.
    struct proc_group *cg = (struct proc_group *)kzalloc(sizeof(struct proc_group));
    spin_init(&cg->lock, "proc_group");
    cg->refcount = 1;
    cg->live = 1;
    cg->start_tick = timer_ticks();
    inherit_identity(cg, pg);
    copy_program(cg, pg);

    spin_lock(&pg->lock);
    cg->root_pt = vmm_clone_user_table(pg->root_pt);
    cg->brk_base = pg->brk_base;
    cg->brk_cur = pg->brk_cur;
    cg->mmap_next = pg->mmap_next;
    cg->pgid = pg->pgid;
    cg->sid = pg->sid;
    memcpy(cg->sigactions, pg->sigactions, sizeof(cg->sigactions));
    for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
        if (pg->fds[fd]) {
            cg->fds[fd] = vfs_dup(pg->fds[fd]);
            cg->fd_flags[fd] = pg->fd_flags[fd];
        }
    }
    spin_unlock(&pg->lock);

    paddr_t kstack = alloc_pages(PROC_KSTACK_PAGES);

    spin_lock(&proc_lock);
    struct process *child = alloc_slot_locked();
    if (!child) {
        spin_unlock(&proc_lock);
        free_pages(kstack, PROC_KSTACK_PAGES);
        for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
            if (cg->fds[fd]) {
                vfs_close(cg->fds[fd]);
            }
        }
        vnode_put(cg->cwd);
        vmm_destroy_user_table(cg->root_pt);
        kfree(cg->cmdline);
        kfree(cg->exe_path);
        kfree(cg);
        return -EAGAIN;
    }

    child->pid = ++proc_last_pid;
    child->tgid = child->pid;
    child->parent_pid = parent->tgid;
    child->is_thread = false;
    child->group = cg;
    child->root_pt = cg->root_pt;
    child->kstack = kstack;
    child->sig_mask = parent->sig_mask;
    child->altstack_sp = parent->altstack_sp;
    child->altstack_size = parent->altstack_size;
    cg->tgid = child->tgid;
    if (flags & CLONE_CHILD_CLEARTID) {
        child->clear_child_tid = ctid_va;
    }

    uintptr_t kstack_top = (uintptr_t)child->kstack + PROC_KSTACK_SIZE;
    struct trap_frame *tf = (struct trap_frame *)(kstack_top - sizeof(struct trap_frame));
    *tf = *parent_tf;
    if (child_stack != 0) {
        tf->sp = child_stack;
    }
    if (flags & CLONE_SETTLS) {
        tf->tp = tls;
    }
    tf->a0 = 0; // Child returns 0 from fork/clone

    child->initial_tf = tf;
    child->ctx.ra = (uint64_t)(uintptr_t)user_proc_trampoline;
    child->ctx.sp = (uint64_t)(uintptr_t)tf;

    int child_pid = child->pid;
    if ((flags & CLONE_PARENT_SETTID) && ptid_va != 0) {
        copy_to_user(parent->root_pt, ptid_va, &child_pid, sizeof(child_pid));
    }
    if ((flags & CLONE_CHILD_SETTID) && ctid_va != 0) {
        copy_to_user(child->root_pt, ctid_va, &child_pid, sizeof(child_pid));
    }

    fp_save(child->fp);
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

    paddr_t kstack = alloc_pages(PROC_KSTACK_PAGES);

    spin_lock(&proc_lock);
    struct process *child = alloc_slot_locked();
    if (!child) {
        spin_unlock(&proc_lock);
        free_pages(kstack, PROC_KSTACK_PAGES);
        return -EAGAIN;
    }

    child->pid = ++proc_last_pid;
    child->tgid = parent->tgid;
    child->parent_pid = parent->parent_pid;
    child->is_thread = true;
    child->group = parent->group;
    child->group->refcount++;
    child->group->live++;
    child->root_pt = parent->root_pt;
    child->kstack = kstack;
    child->sig_mask = parent->sig_mask;
    if (flags & CLONE_CHILD_CLEARTID) {
        child->clear_child_tid = ctid_va;
    }

    uintptr_t kstack_top = (uintptr_t)child->kstack + PROC_KSTACK_SIZE;
    struct trap_frame *tf = (struct trap_frame *)(kstack_top - sizeof(struct trap_frame));
    *tf = *parent_tf;
    tf->sp = child_stack;
    tf->a0 = 0;
    if (flags & CLONE_SETTLS) {
        tf->tp = tls;
    }

    child->initial_tf = tf;
    child->ctx.ra = (uint64_t)(uintptr_t)user_proc_trampoline;
    child->ctx.sp = (uint64_t)(uintptr_t)tf;

    int child_tid = child->pid;
    if ((flags & CLONE_PARENT_SETTID) && ptid_va != 0) {
        copy_to_user(parent->root_pt, ptid_va, &child_tid, sizeof(child_tid));
    }
    if ((flags & CLONE_CHILD_SETTID) && ctid_va != 0) {
        copy_to_user(parent->root_pt, ctid_va, &child_tid, sizeof(child_tid));
    }

    fp_save(child->fp);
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
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *t = &procs[i];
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
    void *file_buf = NULL;
    size_t file_size = 0;
    struct vnode *vn = NULL;
    char *exe_path = NULL;
    int err = vfs_read_exec(path, &file_buf, &file_size, &vn, &exe_path);
    if (err != 0) {
        return err;
    }
    uint32_t exec_mode = vn->mode;
    uint32_t exec_uid = vn->uid;
    uint32_t exec_gid = vn->gid;
    vnode_put(vn);

    // Handle shebang (#!interpreter [optional-arg]) scripts.
    const uint8_t *bytes = (const uint8_t *)file_buf;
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
        vfs_free_file_buf(file_buf, file_size);
        kfree(exe_path);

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

    if (!elf64_validate(file_buf, file_size)) {
        vfs_free_file_buf(file_buf, file_size);
        kfree(exe_path);
        return -ENOEXEC;
    }

    int thread_err = stop_other_threads();
    if (thread_err != 0) {
        vfs_free_file_buf(file_buf, file_size);
        kfree(exe_path);
        return thread_err;
    }

    struct proc_group *ids = proc_current()->group;
    if (exec_mode & S_ISUID) {
        ids->euid = exec_uid;
    }
    if (exec_mode & S_ISGID) {
        ids->egid = exec_gid;
    }
    ids->suid = ids->euid;
    ids->sgid = ids->egid;

    paddr_t new_root_pt = vmm_create_user_table();
    struct elf64_load_info info;
    elf64_load(new_root_pt, file_buf, file_size, &info);
    vfs_free_file_buf(file_buf, file_size);

    vaddr_t new_sp = setup_user_stack(new_root_pt, argc, argv, envc, envp, &info);

    struct process *p = proc_current();
    struct proc_group *g = p->group;
    paddr_t old_root_pt = g->root_pt;
    set_program(g, comm ? comm : path, exe_path, argc, argv);
    g->rss_pages = info.pages + USER_STACK_PAGES;

    spin_lock(&g->lock);
    // Close FD_CLOEXEC descriptors.
    for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
        if (g->fds[fd] && (g->fd_flags[fd] & FD_CLOEXEC)) {
            struct file *cf = g->fds[fd];
            g->fds[fd] = NULL;
            g->fd_flags[fd] = 0;
            spin_unlock(&g->lock);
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
    g->root_pt = new_root_pt;
    g->brk_base = info.brk_base;
    g->brk_cur = info.brk_base;
    g->mmap_next = USER_MMAP_BASE;
    p->root_pt = new_root_pt;
    p->clear_child_tid = 0;
    p->altstack_sp = 0;
    p->altstack_size = 0;
    memset(p->fp, 0, sizeof(p->fp));
    fp_restore(p->fp);
    spin_unlock(&g->lock);

    // Switch hardware satp to the new page table before destroying the old one.
    vmm_switch(new_root_pt);
    if (old_root_pt && old_root_pt != vmm_kernel_root()) {
        vmm_destroy_user_table(old_root_pt);
    }

    uint64_t saved_ktp = tf->kernel_tp;
    memset(tf, 0, sizeof(*tf));
    tf->sp = new_sp;
    tf->sepc = info.entry;
    tf->sstatus = SSTATUS_SPIE | SSTATUS_FS_INITIAL;
    tf->kernel_tp = saved_ktp;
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

int proc_wait(int target_pid, int options, int *out_wstatus, struct ksiginfo *info)
{
    struct process *cur = proc_current();
    spin_lock(&proc_lock);
    for (;;) {
        bool has_child = false;
        for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
            struct process *p = &procs[i];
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
                    p->auto_reap = true; // Released once it has left its kernel stack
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
        int ret = !has_child ? -ECHILD : (options & WNOHANG) ? 0
                : sched_sleep_locked((uint64_t)(uintptr_t)cur->group, 0, true);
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
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state != PROC_UNUSED && !p->is_thread && p->tgid == target && p->group) {
            p->group->pgid = new_pgid;
            spin_unlock(&proc_lock);
            return 0;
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
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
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
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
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
    cur->group->pgid = cur->tgid;
    int sid = cur->group->sid;
    spin_unlock(&proc_lock);
    return sid;
}

// getpriority() and setpriority(). The scheduler does not use nice values yet.
long proc_priority(int which, int who, bool set, int nice)
{
    struct process *cur = proc_current();
    if (which < 0 || which > 2) {
        return -EINVAL;
    }
    nice = nice < -20 ? -20 : nice > 19 ? 19 : nice;
    long ret = -ESRCH;
    spin_lock(&proc_lock);
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        struct proc_group *g = p->group;
        if (p->state == PROC_UNUSED || p->is_thread || !g || g->dead) {
            continue;
        }
        bool match = which == 0 ? p->tgid == (who ? who : cur->tgid)
                   : which == 1 ? g->pgid == (who ? who : cur->group->pgid)
                                : g->uid == (who ? (uint32_t)who : cur->group->uid);
        if (!match) {
            continue;
        }
        if (!set) {
            long prio = 20 - g->nice; // Biased so that valid results are positive
            ret = prio > ret ? prio : ret;
        } else if (cur->group->euid != 0 && (cur->group->euid != g->uid || nice < g->nice)) {
            ret = cur->group->euid != g->uid ? -EPERM : -EACCES;
        } else {
            g->nice = nice;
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
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state == PROC_UNUSED || p->parent_pid != tgid || p->tgid == tgid) {
            continue;
        }
        p->parent_pid = 1;
        if (!p->is_thread) {
            p->orphan = true;
            p->auto_reap = p->auto_reap || (p->state == PROC_EXITED && p->group->dead);
        }
    }
}

// Exit the calling thread. The last thread out releases the process's resources.
void proc_exit_thread(int wstatus)
{
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    proc_release_held();

    if (p->clear_child_tid != 0) {
        int zero = 0;
        copy_to_user(p->root_pt, p->clear_child_tid, &zero, sizeof(zero));
        proc_futex_wake(p->clear_child_tid, 1);
        p->clear_child_tid = 0;
    }

    spin_lock(&proc_lock);
    if (!p->is_thread && !g->exiting) {
        g->exit_status = wstatus;
    }
    bool last = --g->live == 0;
    sched_wakeup_locked((uint64_t)(uintptr_t)&g->live);
    spin_unlock(&proc_lock);

    if (last) {
        for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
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
        paddr_t root = g->root_pt;
        p->root_pt = vmm_kernel_root();
        g->root_pt = 0;
        vmm_switch(p->root_pt);
        vmm_destroy_user_table(root);
    }

    spin_lock(&proc_lock);
    p->state = p->is_thread ? PROC_ZOMBIE_THREAD : PROC_EXITED;
    if (last) {
        g->dead = true;
        g->stopped = false;
        reparent_children_locked(p->tgid);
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
        for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
            struct process *p = &procs[i];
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
