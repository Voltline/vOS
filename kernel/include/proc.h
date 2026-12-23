// FILE: kernel/include/proc.h
// Process/Thread Control Block (PCB/TCB), shared proc_group, futex, signals, and SMP scheduler

#pragma once

#include "common.h"
#include "smp.h"
#include "trap.h"
#include "vfs.h"

#define PROC_MAX          64
#define PROC_MAX_FDS      64
#define PROC_MAX_ARGS     128
#define PROC_ARG_MAX_LEN  256
#define PROC_MAX_ENVS     64
#define PROC_ENV_MAX_LEN  256
#define PROC_KSTACK_PAGES 4
#define PROC_KSTACK_SIZE  (PROC_KSTACK_PAGES * 4096UL)

#define FD_CLOEXEC 1U
#define WNOHANG    1

// User virtual address layout (Sv39 low canonical half):
//   0x00010000 .. brk_cur      : ELF segments + brk heap
//   0x20000000 ..              : mmap region
//   0x3FF00000 .. 0x40000000   : user stack (1 MiB)
//   0x40000000 .. 0x40001000   : read-exec sigreturn trampoline page (W^X)
#define USER_MMAP_BASE    0x20000000UL
#define USER_STACK_PAGES  256
#define USER_STACK_SIZE   (USER_STACK_PAGES * 4096UL)
#define USER_STACK_TOP    0x40000000UL
#define USER_SIGTRAMP_VA  0x40000000UL

// Signal constants (Linux RISC-V)
#define NSIG        64
#define SIG_DFL     0UL
#define SIG_IGN     1UL
#define SIGINT      2
#define SIGKILL     9
#define SIGUSR1     10
#define SIGUSR2     12
#define SIGPIPE     13
#define SIGALRM     14
#define SIGTERM     15
#define SIGCHLD     17
#define SIGCONT     18
#define SIGSTOP     19
#define SIGURG      23
#define SIGWINCH    28

#define SA_RESTORER 0x04000000UL
#define SA_NODEFER  0x40000000UL
#define SA_RESETHAND 0x80000000UL

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

// Clone flags (Linux)
#define CLONE_VM             0x00000100UL
#define CLONE_FS             0x00000200UL
#define CLONE_FILES          0x00000400UL
#define CLONE_SIGHAND        0x00000800UL
#define CLONE_THREAD         0x00010000UL
#define CLONE_SETTLS         0x00080000UL
#define CLONE_PARENT_SETTID  0x00100000UL
#define CLONE_CHILD_CLEARTID 0x00200000UL
#define CLONE_CHILD_SETTID   0x01000000UL

// Futex operations (Linux)
#define FUTEX_WAIT           0
#define FUTEX_WAKE           1
#define FUTEX_WAIT_BITSET    9
#define FUTEX_WAKE_BITSET    10
#define FUTEX_PRIVATE_FLAG   128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_CMD_MASK       (~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME))

enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNABLE,
    PROC_RUNNING,
    PROC_SLEEPING,
    PROC_EXITED,
    PROC_ZOMBIE_THREAD,
};

struct cpu_context {
    uint64_t ra;
    uint64_t sp;
    uint64_t s0;
    uint64_t s1;
    uint64_t s2;
    uint64_t s3;
    uint64_t s4;
    uint64_t s5;
    uint64_t s6;
    uint64_t s7;
    uint64_t s8;
    uint64_t s9;
    uint64_t s10;
    uint64_t s11;
};

struct proc_sigaction {
    vaddr_t handler;
    uint64_t flags;
    vaddr_t restorer;
    uint64_t mask;
};

struct proc_group {
    int tgid;
    int pgid;
    int sid;
    uint32_t umask;
    int refcount;
    struct spinlock lock;
    paddr_t root_pt;
    vaddr_t brk_base;
    vaddr_t brk_cur;
    vaddr_t mmap_next;
    char cwd[VFS_PATH_MAX];
    struct file *fds[PROC_MAX_FDS];
    uint8_t fd_flags[PROC_MAX_FDS];
    struct proc_sigaction sigactions[NSIG];
};

struct process {
    int pid;        // Unique thread ID (tid); equals tgid for main thread
    int tgid;       // Thread group ID (POSIX pid)
    int parent_pid;
    bool is_thread;
    enum proc_state state;
    int exit_code;
    paddr_t root_pt;
    paddr_t kstack;
    struct proc_group *group;
    vaddr_t clear_child_tid;
    uint64_t wait_chan;
    uint64_t wake_tick;
    uint64_t sig_pending;
    uint64_t sig_mask;
    struct cpu_context ctx;
    struct trap_frame *initial_tf;
};

void proc_init(void);
void proc_init_secondary(uint64_t hartid);
struct process *proc_current(void);
struct process *proc_spawn_elf(const void *elf_data, size_t elf_size,
                               int parent_pid, int argc, const char *const *argv,
                               int envc, const char *const *envp);
int proc_spawn_path(const char *path, int argc, const char *const *argv);
int proc_spawn_path_env(const char *path, int argc, const char *const *argv,
                        int envc, const char *const *envp);
int proc_clone(struct trap_frame *parent_tf, uint64_t flags, vaddr_t child_stack,
               vaddr_t ptid_va, uint64_t tls, vaddr_t ctid_va);
int proc_execve(struct trap_frame *tf, const char *path, int argc, const char *const *argv,
                int envc, const char *const *envp);
int proc_wait(int target_pid, int *out_exit_code);
int proc_wait_ex(int target_pid, int options, int *out_wstatus);
int proc_setpgid(int pid, int pgid);
int proc_getpgid(int pid);
int proc_getsid(int pid);
int proc_setsid(void);
uint32_t proc_umask(uint32_t new_mask);
void proc_yield(void);
void proc_tick(uint64_t now_ticks);
void proc_sleep_ticks(uint64_t ticks_to_sleep);
long proc_futex_wait(vaddr_t uaddr, uint32_t expected, uint64_t timeout_ticks);
long proc_futex_wake(vaddr_t uaddr, int max_wake);
void proc_exit(int exit_code);
void proc_exit_thread(int exit_code);
void proc_exit_group(int exit_code);
bool proc_has_runnable_user(void);
int proc_get_exit_code(int pid, int *out_code);

// Signal API
int proc_send_signal(int target_pid, int sig, bool by_tid);
int proc_send_pgrp_signal(int pgid, int sig);
void signal_deliver(struct trap_frame *f);
long signal_return(struct trap_frame *f);

int proc_fd_alloc(struct process *p, struct file *f);
int proc_fd_alloc_flags(struct process *p, struct file *f, uint8_t fd_flags);
struct file *proc_fd_get(struct process *p, int fd);
int proc_fd_get_flags(struct process *p, int fd);
int proc_fd_set_flags(struct process *p, int fd, uint8_t fd_flags);
int proc_fd_close(struct process *p, int fd);
int proc_fd_dup(struct process *p, int oldfd);
int proc_fd_dup_min(struct process *p, int oldfd, int min_fd, bool cloexec);
int proc_fd_dup2(struct process *p, int oldfd, int newfd);
int proc_fd_dup3(struct process *p, int oldfd, int newfd, bool cloexec);
