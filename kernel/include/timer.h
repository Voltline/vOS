// FILE: kernel/include/timer.h
// Clocks, kernel timers, interval timers, and POSIX per-process timers

#pragma once

#include "common.h"

struct proc_group;

// Linux clock IDs. Negative IDs are the CPU-time clocks of a given process or thread.
#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7
#define CLOCK_REALTIME_ALARM     8
#define CLOCK_BOOTTIME_ALARM     9
#define CLOCK_TAI                11

#define TIMER_ABSTIME 1

#define NO_DEADLINE (~0UL) // Later than any time

// A timer that calls `fire` with proc_lock held, possibly from an interrupt. `count` is the number
// of expirations since the last call. `fire` must not set or cancel timers.
struct ktimer {
    struct ktimer *next; // List of armed timers
    int clock;           // Clock of `expires`: CLOCK_REALTIME, CLOCK_MONOTONIC, or a CPU-time clock
    uint64_t expires;    // Nanoseconds; 0 = disarmed
    uint64_t interval;
    void (*fire)(struct ktimer *t, uint64_t count);
    void *arg;
};

// User ABI
struct linux_itimerspec {
    int64_t interval_sec, interval_nsec;
    int64_t value_sec, value_nsec;
};

int read_timespec(vaddr_t va, uint64_t *out_ns); // 0, -EFAULT, or -EINVAL
int read_itimerspec(vaddr_t va, uint64_t *value, uint64_t *interval);
// Monotonic deadline (never 0) for the time `ns` of CLOCK_REALTIME or CLOCK_MONOTONIC.
uint64_t clock_deadline(int clock, uint64_t ns);
// Monotonic deadline (never 0) for a relative timeout of the current system call.
uint64_t deadline_after(uint64_t ns);

// The functions ending in _locked need proc_lock.
void timer_set_locked(struct ktimer *t, int clock, bool absolute, uint64_t value, uint64_t interval);
void timer_cancel_locked(struct ktimer *t);
struct linux_itimerspec timer_get_locked(const struct ktimer *t);
// Aim the timer interrupt at the CPU-time timers that `p` makes progress on now that it runs.
void timers_switch_in_locked(struct process *p);
// Make timerfds armed with TFD_TIMER_CANCEL_ON_SET report the change of the wall clock.
void timerfd_clock_was_set_locked(void);
// Fire the timers that are due. Returns the earliest monotonic deadline of the others.
uint64_t timers_run_locked(void);
// Delete the POSIX timers of a process and, when it exits, its interval timers.
void timers_release(struct proc_group *g, bool exiting);

long sys_clock_gettime(int id, vaddr_t tp_va);
long sys_clock_settime(int id, vaddr_t tp_va);
long sys_clock_getres(int id, vaddr_t res_va);
long sys_clock_nanosleep(int id, int flags, vaddr_t req_va, vaddr_t rem_va);
long sys_itimer(int which, vaddr_t new_va, vaddr_t old_va); // new_va == 0 only queries
long sys_timer_create(int id, vaddr_t event_va, vaddr_t timer_va);
long sys_timer_settime(int timer, int flags, vaddr_t new_va, vaddr_t old_va);
long sys_timer_gettime(int timer, vaddr_t cur_va);
long sys_timer_getoverrun(int timer);
long sys_timer_delete(int timer);

// kernel/fs/eventfd.c
long sys_eventfd2(uint32_t count, int flags);
long sys_signalfd4(int fd, vaddr_t mask_va, size_t mask_size, int flags);
long sys_timerfd_create(int id, int flags);
long sys_timerfd_settime(int fd, int flags, vaddr_t new_va, vaddr_t old_va);
long sys_timerfd_gettime(int fd, vaddr_t cur_va);
