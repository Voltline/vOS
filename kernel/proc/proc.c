// FILE: kernel/proc.c
// Process management, FD tables, RV64 context switching, and round-robin scheduling

#include "proc.h"
#include "elf.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"

static struct process procs[PROC_MAX];
static struct process *current_proc = NULL;
static struct process *idle_proc = NULL;
static int next_pid = 1;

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
    trap_return(current_proc->initial_tf);
}

void proc_init(void)
{
    memset(procs, 0, sizeof(procs));

    idle_proc = &procs[0];
    idle_proc->pid = 0;
    idle_proc->state = PROC_RUNNING;
    idle_proc->root_pt = vmm_kernel_root();
    strcpy(idle_proc->cwd, "/");
    current_proc = idle_proc;
}

struct process *proc_current(void)
{
    return current_proc;
}

int proc_fd_alloc(struct process *p, struct file *f)
{
    for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
        if (!p->fds[fd]) {
            p->fds[fd] = f;
            return fd;
        }
    }
    return -EMFILE;
}

struct file *proc_fd_get(struct process *p, int fd)
{
    if (fd < 0 || fd >= PROC_MAX_FDS) {
        return NULL;
    }
    return p->fds[fd];
}

int proc_fd_close(struct process *p, int fd)
{
    if (fd < 0 || fd >= PROC_MAX_FDS || !p->fds[fd]) {
        return -EBADF;
    }
    vfs_close(p->fds[fd]);
    p->fds[fd] = NULL;
    return 0;
}

int proc_fd_dup(struct process *p, int oldfd)
{
    struct file *f = proc_fd_get(p, oldfd);
    if (!f) {
        return -EBADF;
    }
    int newfd = proc_fd_alloc(p, vfs_dup(f));
    if (newfd < 0) {
        vfs_close(f);
        return newfd;
    }
    return newfd;
}

int proc_fd_dup2(struct process *p, int oldfd, int newfd)
{
    struct file *f = proc_fd_get(p, oldfd);
    if (!f || newfd < 0 || newfd >= PROC_MAX_FDS) {
        return -EBADF;
    }
    if (oldfd == newfd) {
        return newfd;
    }
    if (p->fds[newfd]) {
        vfs_close(p->fds[newfd]);
        p->fds[newfd] = NULL;
    }
    p->fds[newfd] = vfs_dup(f);
    return newfd;
}

static void proc_init_stdio(struct process *p)
{
    if (current_proc && current_proc->pid > 0) {
        struct file *fallback = NULL;
        for (int fd = 0; fd < 3; fd++) {
            if (current_proc->fds[fd]) {
                p->fds[fd] = vfs_dup(current_proc->fds[fd]);
            } else {
                if (!fallback) {
                    int err = 0;
                    fallback = vfs_open("/dev/console", O_RDWR, &err);
                    if (!fallback) {
                        PANIC("proc_init_stdio: failed to open /dev/console (err=%d)", err);
                    }
                    p->fds[fd] = fallback;
                } else {
                    p->fds[fd] = vfs_dup(fallback);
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
    p->fds[0] = console;
    p->fds[1] = vfs_dup(console);
    p->fds[2] = vfs_dup(console);
}

// ELF auxiliary vector types (Linux ABI)
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_RANDOM 25

static vaddr_t setup_user_stack(paddr_t root_pt, int argc, const char *const *argv,
                                int envc, const char *const *envp,
                                const struct elf64_load_info *info)
{
    for (size_t i = 0; i < USER_STACK_PAGES; i++) {
        paddr_t page = alloc_page();
        vaddr_t va = USER_STACK_TOP - USER_STACK_SIZE + i * PAGE_SIZE;
        vmm_map_page(root_pt, va, page, PTE_R | PTE_W | PTE_U);
    }

    vaddr_t sp = USER_STACK_TOP;

    // 1. Place 16 bytes of pseudo-random seed for AT_RANDOM (used by musl SSP/malloc).
    uint8_t rand_bytes[16] = {
        0x76, 0x4f, 0x53, 0x36, 0x34, 0xde, 0xad, 0xbe,
        0xef, 0xca, 0xfe, 0xba, 0xbe, 0x12, 0x34, 0x56,
    };
    sp -= sizeof(rand_bytes);
    vaddr_t random_va = sp;
    copy_to_user(root_pt, random_va, rand_bytes, sizeof(rand_bytes));

    // 2. Place envp[0..envc-1] strings on the user stack.
    if (envc < 0 || !envp) {
        envc = 0;
    }
    if (envc > PROC_MAX_ENVS) {
        envc = PROC_MAX_ENVS;
    }
    vaddr_t envp_vas[PROC_MAX_ENVS];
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

    // 3. Place argv[0..argc-1] strings on the user stack.
    if (argc <= 0 || !argv) {
        static const char *default_argv[1] = {"/bin/init"};
        argc = 1;
        argv = default_argv;
    }
    if (argc > PROC_MAX_ARGS) {
        argc = PROC_MAX_ARGS;
    }

    vaddr_t argv_vas[PROC_MAX_ARGS];
    for (int i = argc - 1; i >= 0; i--) {
        const char *arg = argv[i] ? argv[i] : "";
        size_t len = 0;
        while (arg[len]) {
            len++;
        }
        len++; // include NUL terminator
        sp -= len;
        argv_vas[i] = sp;
        copy_to_user(root_pt, sp, arg, len);
    }

    // 4. Build initial Linux/musl stack frame: argc, argv[], NULL, envp[], NULL, auxv[].
    uint64_t frame[PROC_MAX_ARGS + PROC_MAX_ENVS + 16];
    int idx = 0;
    frame[idx++] = (uint64_t)argc;
    for (int i = 0; i < argc; i++) {
        frame[idx++] = argv_vas[i];
    }
    frame[idx++] = 0; // argv[argc] = NULL
    for (int i = 0; i < envc; i++) {
        frame[idx++] = envp_vas[i];
    }
    frame[idx++] = 0; // envp[envc] = NULL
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
    return sp;
}

struct process *proc_spawn_elf(const void *elf_data, size_t elf_size,
                               int parent_pid, int argc, const char *const *argv,
                               int envc, const char *const *envp)
{
    struct process *p = NULL;
    for (int i = 1; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_UNUSED) {
            p = &procs[i];
            break;
        }
    }
    if (!p) {
        return NULL;
    }

    memset(p, 0, sizeof(*p));
    p->pid = next_pid++;
    p->parent_pid = parent_pid;
    p->root_pt = vmm_create_user_table();
    p->kstack = alloc_pages(PROC_KSTACK_PAGES);

    struct elf64_load_info info;
    elf64_load(p->root_pt, elf_data, elf_size, &info);
    p->brk_base = info.brk_base;
    p->brk_cur = info.brk_base;
    p->mmap_next = USER_MMAP_BASE;
    if (current_proc && current_proc->cwd[0]) {
        strcpy(p->cwd, current_proc->cwd);
    } else {
        strcpy(p->cwd, "/");
    }

    vaddr_t user_sp = setup_user_stack(p->root_pt, argc, argv, envc, envp, &info);

    proc_init_stdio(p);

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

    int parent_pid = current_proc ? current_proc->pid : 0;
    struct process *child = proc_spawn_elf(elf_buf, elf_size, parent_pid,
                                           argc, argv, envc, envp);
    vfs_free_file_buf(elf_buf, elf_size);

    if (!child) {
        return -EAGAIN;
    }
    return child->pid;
}

int proc_spawn_path(const char *path, int argc, const char *const *argv)
{
    return proc_spawn_path_env(path, argc, argv, 0, NULL);
}

int proc_wait(int target_pid, int *out_exit_code)
{
    int my_pid = current_proc->pid;

    for (;;) {
        bool has_matching_child = false;
        for (int i = 1; i < PROC_MAX; i++) {
            struct process *p = &procs[i];
            if (p->state == PROC_UNUSED || p->parent_pid != my_pid) {
                continue;
            }
            if (target_pid > 0 && p->pid != target_pid) {
                continue;
            }
            has_matching_child = true;
            if (p->state == PROC_EXITED) {
                int pid = p->pid;
                if (out_exit_code) {
                    *out_exit_code = p->exit_code;
                }
                if (p->root_pt) {
                    vmm_destroy_user_table(p->root_pt);
                }
                if (p->kstack) {
                    free_pages(p->kstack, PROC_KSTACK_PAGES);
                }
                memset(p, 0, sizeof(*p));
                p->state = PROC_UNUSED;
                return pid;
            }
        }

        if (!has_matching_child) {
            return -ECHILD;
        }
        proc_yield();
    }
}

void proc_yield(void)
{
    if (!current_proc) {
        return;
    }

    int cur_idx = (int)(current_proc - procs);
    struct process *next = NULL;

    for (int offset = 1; offset <= PROC_MAX; offset++) {
        int idx = (cur_idx + offset) % PROC_MAX;
        if (idx == 0) {
            continue;
        }
        if (procs[idx].state == PROC_RUNNABLE) {
            next = &procs[idx];
            break;
        }
    }

    if (!next) {
        if (current_proc->state == PROC_RUNNING) {
            return;
        }
        next = idle_proc;
    }

    if (next == current_proc) {
        return;
    }

    struct process *prev = current_proc;
    if (prev->state == PROC_RUNNING) {
        prev->state = PROC_RUNNABLE;
    }
    next->state = PROC_RUNNING;
    current_proc = next;

    vmm_switch(next->root_pt);
    switch_context(&prev->ctx, &next->ctx);
}

void proc_exit(int exit_code)
{
    for (int fd = 0; fd < PROC_MAX_FDS; fd++) {
        if (current_proc->fds[fd]) {
            vfs_close(current_proc->fds[fd]);
            current_proc->fds[fd] = NULL;
        }
    }
    current_proc->exit_code = exit_code;
    current_proc->state = PROC_EXITED;
    proc_yield();
    PANIC("proc_exit: returned after exit");
}

bool proc_has_runnable_user(void)
{
    for (int i = 1; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_RUNNABLE || procs[i].state == PROC_RUNNING) {
            return true;
        }
    }
    return false;
}

int proc_get_exit_code(int pid, int *out_code)
{
    for (int i = 1; i < PROC_MAX; i++) {
        if (procs[i].pid == pid && procs[i].state == PROC_EXITED) {
            if (out_code) {
                *out_code = procs[i].exit_code;
            }
            return 0;
        }
    }
    return -1;
}
