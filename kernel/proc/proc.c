// FILE: kernel/proc/proc.c
// SMP process/thread management, fork, execve, shared proc_group, futex, signals, and scheduling

#include "proc.h"
#include "elf.h"
#include "kernel.h"
#include "mm.h"
#include "smp.h"
#include "syscall.h"

static struct process procs[PROC_MAX];
static struct spinlock proc_lock = SPINLOCK_INIT("proc");
static int next_pid = 1;

// User-space signal frame pushed onto the user stack when delivering a signal.
struct vos_sigframe {
    struct trap_frame saved_tf;
    uint64_t saved_mask;
    uint64_t _pad;
};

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

static void user_proc_trampoline(void)
{
    // Release proc_lock acquired by the previous context in proc_yield().
    spin_unlock(&proc_lock);
    trap_return(proc_current()->initial_tf);
}

static void proc_reap_zombie_threads_locked(void)
{
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state == PROC_ZOMBIE_THREAD) {
            paddr_t ks = p->kstack;
            struct proc_group *g = p->group;
            bool destroy_group = false;
            paddr_t destroy_pt = 0;
            if (g) {
                g->refcount--;
                if (g->refcount <= 0) {
                    destroy_group = true;
                    destroy_pt = g->root_pt;
                }
            }
            memset(p, 0, sizeof(*p));
            p->state = PROC_UNUSED;
            if (ks) {
                free_pages(ks, PROC_KSTACK_PAGES);
            }
            if (destroy_group) {
                for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
                    if (g->fds[fd]) {
                        vfs_close(g->fds[fd]);
                        g->fds[fd] = NULL;
                    }
                }
                if (destroy_pt) {
                    vmm_destroy_user_table(destroy_pt);
                }
                kfree(g);
            }
        }
    }
}

void proc_init(void)
{
    memset(procs, 0, sizeof(procs));
    spin_init(&proc_lock, "proc");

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

struct file *proc_fd_get(struct process *p, int fd)
{
    if (!p || !p->group || fd < 0 || fd >= PROC_MAX_FDS) {
        return NULL;
    }
    return p->group->fds[fd];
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
    struct file *f = proc_fd_get(p, oldfd);
    if (!f || newfd < 0 || newfd >= PROC_MAX_FDS) {
        return -EBADF;
    }
    if (oldfd == newfd) {
        return newfd;
    }
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    struct file *prev = g->fds[newfd];
    g->fds[newfd] = vfs_dup(f);
    g->fd_flags[newfd] = cloexec ? FD_CLOEXEC : 0;
    spin_unlock(&g->lock);
    if (prev) {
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
                    int err = 0;
                    fallback = vfs_open("/dev/console", O_RDWR, &err);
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

    int err = 0;
    struct file *console = vfs_open("/dev/console", O_RDWR, &err);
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

    uint8_t rand_bytes[16] = {
        0x76, 0x4f, 0x53, 0x36, 0x34, 0xde, 0xad, 0xbe,
        0xef, 0xca, 0xfe, 0xba, 0xbe, 0x12, 0x34, 0x56,
    };
    sp -= sizeof(rand_bytes);
    vaddr_t random_va = sp;
    copy_to_user(root_pt, random_va, rand_bytes, sizeof(rand_bytes));

    if (envc < 0 || !envp) {
        envc = 0;
    }
    if (envc > PROC_MAX_ENVS) {
        envc = PROC_MAX_ENVS;
    }

    vaddr_t *envp_vas = (vaddr_t *)kmalloc(sizeof(vaddr_t) * PROC_MAX_ENVS);
    vaddr_t *argv_vas = (vaddr_t *)kmalloc(sizeof(vaddr_t) * PROC_MAX_ARGS);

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
    if (argc > PROC_MAX_ARGS) {
        argc = PROC_MAX_ARGS;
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
        copy_to_user(root_pt, sp, arg, len);
    }

    size_t max_slots = (size_t)argc + (size_t)envc + 20;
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

struct process *proc_spawn_elf(const void *elf_data, size_t elf_size,
                               int parent_pid, int argc, const char *const *argv,
                               int envc, const char *const *envp)
{
    if (!elf64_validate(elf_data, elf_size)) {
        return NULL;
    }

    struct proc_group *g = (struct proc_group *)kzalloc(sizeof(struct proc_group));
    spin_init(&g->lock, "proc_group");
    g->refcount = 1;
    g->umask = 0022;
    g->root_pt = vmm_create_user_table();

    struct elf64_load_info info;
    elf64_load(g->root_pt, elf_data, elf_size, &info);
    g->brk_base = info.brk_base;
    g->brk_cur = info.brk_base;
    g->mmap_next = USER_MMAP_BASE;

    struct process *cur = proc_current();
    if (cur && cur->group && cur->group->cwd[0]) {
        strcpy(g->cwd, cur->group->cwd);
        g->umask = cur->group->umask;
    } else {
        strcpy(g->cwd, "/");
    }

    vaddr_t user_sp = setup_user_stack(g->root_pt, argc, argv, envc, envp, &info);
    proc_init_stdio(g);

    paddr_t kstack = alloc_pages(PROC_KSTACK_PAGES);

    spin_lock(&proc_lock);
    proc_reap_zombie_threads_locked();
    struct process *p = NULL;
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_UNUSED) {
            p = &procs[i];
            break;
        }
    }
    if (!p) {
        spin_unlock(&proc_lock);
        free_pages(kstack, PROC_KSTACK_PAGES);
        for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
            if (g->fds[fd]) {
                vfs_close(g->fds[fd]);
            }
        }
        vmm_destroy_user_table(g->root_pt);
        kfree(g);
        return NULL;
    }

    memset(p, 0, sizeof(*p));
    p->pid = next_pid++;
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
    p->state = PROC_RUNNABLE;
    spin_unlock(&proc_lock);

    return p;
}

int proc_spawn_path_env(const char *path, int argc, const char *const *argv,
                        int envc, const char *const *envp)
{
    void *elf_buf = NULL;
    size_t elf_size = 0;
    int err = vfs_read_file_all(path, &elf_buf, &elf_size);
    if (err != 0) {
        return err;
    }

    const char *fallback_argv[1] = {path};
    if (argc <= 0 || !argv) {
        argc = 1;
        argv = fallback_argv;
    }

    struct process *cur = proc_current();
    int parent_pid = cur ? cur->tgid : 0;
    struct process *child = proc_spawn_elf(elf_buf, elf_size, parent_pid,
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

    spin_lock(&pg->lock);
    cg->root_pt = vmm_clone_user_table(pg->root_pt);
    cg->brk_base = pg->brk_base;
    cg->brk_cur = pg->brk_cur;
    cg->mmap_next = pg->mmap_next;
    cg->pgid = pg->pgid;
    cg->sid = pg->sid;
    cg->umask = pg->umask;
    strcpy(cg->cwd, pg->cwd);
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
    proc_reap_zombie_threads_locked();
    struct process *child = NULL;
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_UNUSED) {
            child = &procs[i];
            break;
        }
    }
    if (!child) {
        spin_unlock(&proc_lock);
        free_pages(kstack, PROC_KSTACK_PAGES);
        for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
            if (cg->fds[fd]) {
                vfs_close(cg->fds[fd]);
            }
        }
        vmm_destroy_user_table(cg->root_pt);
        kfree(cg);
        return -EAGAIN;
    }

    memset(child, 0, sizeof(*child));
    child->pid = next_pid++;
    child->tgid = child->pid;
    child->parent_pid = parent->tgid;
    child->is_thread = false;
    child->group = cg;
    child->root_pt = cg->root_pt;
    child->kstack = kstack;
    child->sig_mask = parent->sig_mask;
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

    child->state = PROC_RUNNABLE;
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
    if (!(flags & CLONE_VM)) {
        return proc_fork_impl(parent_tf, flags, child_stack, ptid_va, tls, ctid_va);
    }
    if (child_stack == 0) {
        return -EINVAL;
    }

    paddr_t kstack = alloc_pages(PROC_KSTACK_PAGES);

    spin_lock(&proc_lock);
    proc_reap_zombie_threads_locked();
    struct process *child = NULL;
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_UNUSED) {
            child = &procs[i];
            break;
        }
    }
    if (!child) {
        spin_unlock(&proc_lock);
        free_pages(kstack, PROC_KSTACK_PAGES);
        return -EAGAIN;
    }

    memset(child, 0, sizeof(*child));
    child->pid = next_pid++;
    child->tgid = (flags & CLONE_THREAD) ? parent->tgid : child->pid;
    child->parent_pid = parent->tgid;
    child->is_thread = (flags & CLONE_THREAD) != 0;
    child->group = parent->group;
    child->group->refcount++;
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

    child->state = PROC_RUNNABLE;
    spin_unlock(&proc_lock);
    return child_tid;
}

int proc_execve(struct trap_frame *tf, const char *path, int argc, const char *const *argv,
                int envc, const char *const *envp)
{
    void *file_buf = NULL;
    size_t file_size = 0;
    int err = vfs_read_file_all(path, &file_buf, &file_size);
    if (err != 0) {
        return err;
    }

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

        const char **new_argv = (const char **)kmalloc(sizeof(char *) * PROC_MAX_ARGS);
        int new_argc = 0;
        new_argv[new_argc++] = interp;
        if (opt_arg && new_argc < PROC_MAX_ARGS) {
            new_argv[new_argc++] = opt_arg;
        }
        if (new_argc < PROC_MAX_ARGS) {
            new_argv[new_argc++] = path;
        }
        for (int i = 1; i < argc && new_argc < PROC_MAX_ARGS; i++) {
            new_argv[new_argc++] = argv[i];
        }
        int r = proc_execve(tf, interp, new_argc, new_argv, envc, envp);
        kfree(new_argv);
        return r;
    }

    if (!elf64_validate(file_buf, file_size)) {
        vfs_free_file_buf(file_buf, file_size);
        return -ENOEXEC;
    }

    paddr_t new_root_pt = vmm_create_user_table();
    struct elf64_load_info info;
    elf64_load(new_root_pt, file_buf, file_size, &info);
    vfs_free_file_buf(file_buf, file_size);

    vaddr_t new_sp = setup_user_stack(new_root_pt, argc, argv, envc, envp, &info);

    struct process *p = proc_current();
    struct proc_group *g = p->group;
    paddr_t old_root_pt = g->root_pt;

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

static void proc_switch_locked(void)
{
    struct cpu *c = smp_cpu();
    struct process *cur = c->current;
    if (!cur) {
        return;
    }

    proc_reap_zombie_threads_locked();

    int cur_idx = (int)(cur - procs);
    struct process *next = NULL;

    for (int offset = 1; offset <= PROC_MAX; offset++) {
        int idx = (cur_idx + offset) % PROC_MAX;
        if (idx < SMP_MAX_HARTS) {
            continue;
        }
        if (procs[idx].state == PROC_RUNNABLE) {
            next = &procs[idx];
            break;
        }
    }

    if (!next) {
        if (cur->state == PROC_RUNNING) {
            return;
        }
        next = c->idle;
    }

    if (next == cur) {
        return;
    }

    struct process *prev = cur;
    if (prev->state == PROC_RUNNING) {
        prev->state = PROC_RUNNABLE;
    }
    next->state = PROC_RUNNING;
    c->current = next;

    vmm_switch(next->root_pt);
    switch_context(&prev->ctx, &next->ctx);
}

void proc_yield(void)
{
    spin_lock(&proc_lock);
    proc_switch_locked();
    spin_unlock(&proc_lock);
}

void proc_tick(uint64_t now_ticks)
{
    spin_lock(&proc_lock);
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state == PROC_SLEEPING && p->wake_tick != 0 && now_ticks >= p->wake_tick) {
            p->wait_chan = 0;
            p->wake_tick = 0;
            p->state = PROC_RUNNABLE;
        }
    }
    spin_unlock(&proc_lock);
}

void proc_sleep_ticks(uint64_t ticks_to_sleep)
{
    if (ticks_to_sleep == 0) {
        proc_yield();
        return;
    }
    spin_lock(&proc_lock);
    struct process *p = proc_current();
    p->wait_chan = 0;
    p->wake_tick = timer_ticks() + ticks_to_sleep;
    p->state = PROC_SLEEPING;
    proc_switch_locked();
    spin_unlock(&proc_lock);
}

long proc_futex_wait(vaddr_t uaddr, uint32_t expected, uint64_t timeout_ticks)
{
    struct process *p = proc_current();
    paddr_t pa = 0;
    if (!vmm_translate(p->root_pt, uaddr, &pa, NULL)) {
        return -EFAULT;
    }

    spin_lock(&proc_lock);
    uint32_t actual = 0;
    if (!copy_from_user(p->root_pt, &actual, uaddr, sizeof(actual))) {
        spin_unlock(&proc_lock);
        return -EFAULT;
    }
    if (actual != expected) {
        spin_unlock(&proc_lock);
        return -EAGAIN;
    }

    uint64_t deadline = timeout_ticks ? (timer_ticks() + timeout_ticks) : 0;
    p->wait_chan = (uint64_t)pa;
    p->wake_tick = deadline;
    p->state = PROC_SLEEPING;
    proc_switch_locked();

    bool timed_out = (deadline != 0 && timer_ticks() >= deadline && p->wait_chan == 0);
    p->wait_chan = 0;
    p->wake_tick = 0;
    spin_unlock(&proc_lock);

    return timed_out ? -ETIMEDOUT : 0;
}

static long futex_wake_pa_locked(paddr_t pa, int max_wake)
{
    long woken = 0;
    for (int i = SMP_MAX_HARTS; i < PROC_MAX && woken < max_wake; i++) {
        struct process *p = &procs[i];
        if (p->state == PROC_SLEEPING && p->wait_chan == (uint64_t)pa) {
            p->wait_chan = 0;
            p->wake_tick = 0;
            p->state = PROC_RUNNABLE;
            woken++;
        }
    }
    return woken;
}

long proc_futex_wake(vaddr_t uaddr, int max_wake)
{
    if (max_wake <= 0) {
        return 0;
    }
    struct process *p = proc_current();
    paddr_t pa = 0;
    if (!vmm_translate(p->root_pt, uaddr, &pa, NULL)) {
        return -EFAULT;
    }
    spin_lock(&proc_lock);
    long woken = futex_wake_pa_locked(pa, max_wake);
    spin_unlock(&proc_lock);
    return woken;
}

int proc_wait_ex(int target_pid, int options, int *out_wstatus)
{
    struct process *cur = proc_current();
    int my_tgid = cur->tgid;
    int my_pgid = cur->group ? cur->group->pgid : my_tgid;

    for (;;) {
        spin_lock(&proc_lock);
        proc_reap_zombie_threads_locked();
        bool has_matching_child = false;
        for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
            struct process *p = &procs[i];
            if (p->state == PROC_UNUSED || p->is_thread || p->parent_pid != my_tgid) {
                continue;
            }
            if (target_pid > 0 && p->pid != target_pid) {
                continue;
            }
            if (target_pid == 0 && (!p->group || p->group->pgid != my_pgid)) {
                continue;
            }
            if (target_pid < -1 && (!p->group || p->group->pgid != -target_pid)) {
                continue;
            }
            has_matching_child = true;
            if (p->state == PROC_EXITED) {
                bool sibling_alive = false;
                for (int j = SMP_MAX_HARTS; j < PROC_MAX; j++) {
                    if (j != i && procs[j].state != PROC_UNUSED &&
                        procs[j].tgid == p->tgid) {
                        sibling_alive = true;
                        break;
                    }
                }
                if (sibling_alive) {
                    continue;
                }

                int pid = p->pid;
                int code = p->exit_code;
                paddr_t ks = p->kstack;
                struct proc_group *g = p->group;
                memset(p, 0, sizeof(*p));
                p->state = PROC_UNUSED;
                spin_unlock(&proc_lock);

                if (out_wstatus) {
                    if (code >= 128 && code < 192) {
                        *out_wstatus = (code - 128) & 0x7f; // Terminated by signal
                    } else {
                        *out_wstatus = (code & 0xff) << 8;  // Normal exit
                    }
                }
                if (g) {
                    for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
                        if (g->fds[fd]) {
                            vfs_close(g->fds[fd]);
                            g->fds[fd] = NULL;
                        }
                    }
                    if (g->root_pt) {
                        vmm_destroy_user_table(g->root_pt);
                    }
                    kfree(g);
                }
                if (ks) {
                    free_pages(ks, PROC_KSTACK_PAGES);
                }
                return pid;
            }
        }
        spin_unlock(&proc_lock);

        if (!has_matching_child) {
            return -ECHILD;
        }
        if (options & WNOHANG) {
            return 0;
        }
        proc_yield();
    }
}

int proc_wait(int target_pid, int *out_exit_code)
{
    int wstatus = 0;
    int pid = proc_wait_ex(target_pid, 0, &wstatus);
    if (pid > 0 && out_exit_code) {
        if ((wstatus & 0x7f) != 0) {
            *out_exit_code = 128 + (wstatus & 0x7f);
        } else {
            *out_exit_code = (wstatus >> 8) & 0xff;
        }
    }
    return pid;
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
    spin_lock(&proc_lock);
    cur->group->sid = cur->tgid;
    cur->group->pgid = cur->tgid;
    int sid = cur->group->sid;
    spin_unlock(&proc_lock);
    return sid;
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

void proc_exit_thread(int exit_code)
{
    struct process *p = proc_current();

    if (p->clear_child_tid != 0 && p->root_pt) {
        int zero = 0;
        copy_to_user(p->root_pt, p->clear_child_tid, &zero, sizeof(zero));
        paddr_t pa = 0;
        if (vmm_translate(p->root_pt, p->clear_child_tid, &pa, NULL)) {
            spin_lock(&proc_lock);
            futex_wake_pa_locked(pa, 1);
            spin_unlock(&proc_lock);
        }
        p->clear_child_tid = 0;
    }

    spin_lock(&proc_lock);
    p->exit_code = exit_code;
    if (p->is_thread) {
        p->state = PROC_ZOMBIE_THREAD;
    } else {
        // Close FDs if last thread in group.
        if (p->group && p->group->refcount <= 1) {
            struct proc_group *g = p->group;
            spin_unlock(&proc_lock);
            for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
                if (g->fds[fd]) {
                    vfs_close(g->fds[fd]);
                    g->fds[fd] = NULL;
                }
            }
            spin_lock(&proc_lock);
        }
        // Notify parent with SIGCHLD.
        int parent_pid = p->parent_pid;
        for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
            if (procs[i].state != PROC_UNUSED && !procs[i].is_thread &&
                procs[i].tgid == parent_pid) {
                procs[i].sig_pending |= (1UL << SIGCHLD);
                break;
            }
        }
        p->state = PROC_EXITED;
    }
    proc_switch_locked();
    spin_unlock(&proc_lock);
    PANIC("proc_exit_thread: returned after exit");
}

void proc_exit_group(int exit_code)
{
    struct process *cur = proc_current();
    int my_tgid = cur->tgid;

    spin_lock(&proc_lock);
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p != cur && p->state != PROC_UNUSED && p->tgid == my_tgid) {
            p->sig_pending |= (1UL << SIGKILL);
            if (p->state == PROC_SLEEPING) {
                p->wait_chan = 0;
                p->wake_tick = 0;
                p->state = PROC_RUNNABLE;
            }
        }
    }
    spin_unlock(&proc_lock);

    proc_exit_thread(exit_code);
}

void proc_exit(int exit_code)
{
    proc_exit_group(exit_code);
}

bool proc_has_runnable_user(void)
{
    spin_lock(&proc_lock);
    bool alive = false;
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        enum proc_state st = procs[i].state;
        if (st == PROC_RUNNABLE || st == PROC_RUNNING || st == PROC_SLEEPING) {
            alive = true;
            break;
        }
    }
    spin_unlock(&proc_lock);
    return alive;
}

int proc_get_exit_code(int pid, int *out_code)
{
    spin_lock(&proc_lock);
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        if (procs[i].pid == pid && procs[i].state == PROC_EXITED) {
            if (out_code) {
                *out_code = procs[i].exit_code;
            }
            spin_unlock(&proc_lock);
            return 0;
        }
    }
    spin_unlock(&proc_lock);
    return -1;
}

// ===== POSIX Signals =====

int proc_send_pgrp_signal(int pgid, int sig)
{
    if (sig < 0 || sig >= NSIG || pgid <= 0) {
        return -EINVAL;
    }
    spin_lock(&proc_lock);
    bool found = false;
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state == PROC_UNUSED || p->state == PROC_EXITED ||
            p->state == PROC_ZOMBIE_THREAD || !p->group) {
            continue;
        }
        if (p->group->pgid == pgid) {
            found = true;
            if (sig > 0) {
                p->sig_pending |= (1UL << sig);
                if (p->state == PROC_SLEEPING) {
                    p->wait_chan = 0;
                    p->wake_tick = 0;
                    p->state = PROC_RUNNABLE;
                }
            }
        }
    }
    spin_unlock(&proc_lock);
    return found ? 0 : -ESRCH;
}

int proc_send_signal(int target_pid, int sig, bool by_tid)
{
    if (sig < 0 || sig >= NSIG) {
        return -EINVAL;
    }
    if (!by_tid) {
        if (target_pid == 0) {
            struct process *cur = proc_current();
            return proc_send_pgrp_signal(cur && cur->group ? cur->group->pgid : 0, sig);
        }
        if (target_pid < -1) {
            return proc_send_pgrp_signal(-target_pid, sig);
        }
    }

    spin_lock(&proc_lock);
    bool found = false;
    for (int i = SMP_MAX_HARTS; i < PROC_MAX; i++) {
        struct process *p = &procs[i];
        if (p->state == PROC_UNUSED || p->state == PROC_EXITED ||
            p->state == PROC_ZOMBIE_THREAD) {
            continue;
        }
        bool match = by_tid ? (p->pid == target_pid) : (p->tgid == target_pid);
        if (match) {
            found = true;
            if (sig > 0) {
                p->sig_pending |= (1UL << sig);
                if (p->state == PROC_SLEEPING) {
                    p->wait_chan = 0;
                    p->wake_tick = 0;
                    p->state = PROC_RUNNABLE;
                }
            }
            if (by_tid) {
                break;
            }
        }
    }
    spin_unlock(&proc_lock);
    return found ? 0 : -ESRCH;
}

static bool sig_default_ignore(int sig)
{
    return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGCONT;
}

void signal_deliver(struct trap_frame *f)
{
    struct process *p = proc_current();
    if (!p || p->pid == 0 || !p->group) {
        return;
    }

    uint64_t deliverable = p->sig_pending & ~p->sig_mask;
    if (p->sig_pending & (1UL << SIGKILL)) {
        deliverable |= (1UL << SIGKILL);
    }
    if (deliverable == 0) {
        return;
    }

    int sig = 1;
    while (sig < NSIG && !(deliverable & (1UL << sig))) {
        sig++;
    }
    if (sig >= NSIG) {
        return;
    }

    p->sig_pending &= ~(1UL << sig);

    if (sig == SIGKILL) {
        proc_exit_thread(128 + SIGKILL);
        return;
    }

    struct proc_sigaction sa = p->group->sigactions[sig];
    if (sa.handler == SIG_IGN) {
        return;
    }
    if (sa.handler == SIG_DFL) {
        if (sig_default_ignore(sig)) {
            return;
        }
        proc_exit_group(128 + sig);
        return;
    }

    if (sa.flags & SA_RESETHAND) {
        p->group->sigactions[sig].handler = SIG_DFL;
    }

    vaddr_t frame_va = (f->sp - 128UL - sizeof(struct vos_sigframe)) & ~15UL;
    struct vos_sigframe sf;
    sf.saved_tf = *f;
    sf.saved_mask = p->sig_mask;
    sf._pad = 0;

    if (!copy_to_user(p->root_pt, frame_va, &sf, sizeof(sf))) {
        proc_exit_group(128 + sig);
        return;
    }

    p->sig_mask |= sa.mask;
    if (!(sa.flags & SA_NODEFER)) {
        p->sig_mask |= (1UL << sig);
    }

    f->sp = frame_va;
    f->a0 = (uint64_t)sig;
    f->a1 = 0;
    f->a2 = 0;
    f->ra = USER_SIGTRAMP_VA;
    f->sepc = sa.handler;
}

long signal_return(struct trap_frame *f)
{
    struct process *p = proc_current();
    struct vos_sigframe sf;
    if (!copy_from_user(p->root_pt, &sf, f->sp, sizeof(sf))) {
        proc_exit_group(128 + 11);
        return -EFAULT;
    }
    p->sig_mask = sf.saved_mask;
    *f = sf.saved_tf;
    return (long)f->a0;
}
