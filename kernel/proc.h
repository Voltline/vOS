// FILE: kernel/proc.h
// Process Control Block (PCB), kernel context switching, and round-robin scheduler

#pragma once

#include "common.h"
#include "trap.h"

#define PROC_MAX          16
#define PROC_KSTACK_PAGES 2
#define PROC_KSTACK_SIZE  (PROC_KSTACK_PAGES * 4096UL)

// User stack placement (16 KiB at top of 1 GiB mark, 16-byte aligned)
#define USER_STACK_PAGES  4
#define USER_STACK_SIZE   (USER_STACK_PAGES * 4096UL)
#define USER_STACK_TOP    0x40000000UL

enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNABLE,
    PROC_RUNNING,
    PROC_EXITED,
};

// Callee-saved registers preserved across voluntary/preemptive kernel context switches.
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
    enum proc_state state;
    int exit_code;
    paddr_t root_pt;
    paddr_t kstack;
    struct cpu_context ctx;
    struct trap_frame *initial_tf;
};

void proc_init(void);
struct process *proc_current(void);
struct process *proc_spawn_elf(const void *elf_data, size_t elf_size);
void proc_yield(void);
void proc_exit(int exit_code);
bool proc_has_runnable_user(void);
int proc_get_exit_code(int pid, int *out_code);
