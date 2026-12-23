// FILE: kernel/proc.h
// Process Control Block (PCB), FD tables, user memory bounds, and scheduler

#pragma once

#include "common.h"
#include "trap.h"
#include "vfs.h"

#define PROC_MAX          16
#define PROC_MAX_FDS      32
#define PROC_MAX_ARGS     32
#define PROC_ARG_MAX_LEN  128
#define PROC_MAX_ENVS     16
#define PROC_ENV_MAX_LEN  128
#define PROC_KSTACK_PAGES 4
#define PROC_KSTACK_SIZE  (PROC_KSTACK_PAGES * 4096UL)

// User virtual address layout (Sv39 low canonical half):
//   0x00010000 .. brk_cur      : ELF segments + brk heap
//   0x20000000 ..              : anonymous mmap region
//   0x3FF00000 .. 0x40000000   : user stack (1 MiB)
#define USER_MMAP_BASE    0x20000000UL
#define USER_STACK_PAGES  256
#define USER_STACK_SIZE   (USER_STACK_PAGES * 4096UL)
#define USER_STACK_TOP    0x40000000UL

enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNABLE,
    PROC_RUNNING,
    PROC_EXITED,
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

struct process {
    int pid;
    int parent_pid;
    enum proc_state state;
    int exit_code;
    paddr_t root_pt;
    paddr_t kstack;
    vaddr_t brk_base;
    vaddr_t brk_cur;
    vaddr_t mmap_next;
    char cwd[VFS_PATH_MAX];
    struct file *fds[PROC_MAX_FDS];
    struct cpu_context ctx;
    struct trap_frame *initial_tf;
};

void proc_init(void);
struct process *proc_current(void);
struct process *proc_spawn_elf(const void *elf_data, size_t elf_size,
                               int parent_pid, int argc, const char *const *argv,
                               int envc, const char *const *envp);
int proc_spawn_path(const char *path, int argc, const char *const *argv);
int proc_spawn_path_env(const char *path, int argc, const char *const *argv,
                        int envc, const char *const *envp);
int proc_wait(int target_pid, int *out_exit_code);
void proc_yield(void);
void proc_exit(int exit_code);
bool proc_has_runnable_user(void);
int proc_get_exit_code(int pid, int *out_code);

int proc_fd_alloc(struct process *p, struct file *f);
struct file *proc_fd_get(struct process *p, int fd);
int proc_fd_close(struct process *p, int fd);
int proc_fd_dup(struct process *p, int oldfd);
int proc_fd_dup2(struct process *p, int oldfd, int newfd);
