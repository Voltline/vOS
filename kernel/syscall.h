// FILE: kernel/syscall.h
// OpenSBI firmware calls and Linux-aligned RISC-V user syscall definitions

#pragma once

#include "common.h"

struct trap_frame;

// OpenSBI extension IDs
#define SBI_EID_LEGACY_PUTCHAR 0x01L
#define SBI_EID_TIME           0x54494D45L // "TIME"

struct sbiret {
    long error;
    long value;
};

struct sbiret sbi_call(
    long arg0, long arg1, long arg2, long arg3,
    long arg4, long arg5, long fid, long eid);

void sbi_set_timer(uint64_t stime_value);
uint64_t read_time(void);

// Linux RISC-V (asm-generic/unistd.h) syscall numbers (ADR-03)
#define SYS_write       64
#define SYS_exit        93
#define SYS_exit_group  94
#define SYS_sched_yield 124
#define SYS_getpid      172

// Negative errno values
#define ENOSYS 38
#define EBADF  9
#define EFAULT 14

void syscall_dispatch(struct trap_frame *f);
