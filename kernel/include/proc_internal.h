// FILE: kernel/include/proc_internal.h
// State shared by kernel/proc/*.c and kernel/fs/eventfd.c

#pragma once

#include "proc.h"

// Lock order: tty / net / pipe / mutex locks -> proc_lock -> pmm / kheap.
// Every process and thread except the idle contexts, oldest first (protected by proc_lock).
extern struct process *proc_list;
extern int proc_count;
#define for_each_proc(p) for (struct process *p = proc_list; p; p = p->next_proc)
extern struct spinlock proc_lock;
extern int proc_last_pid;

void sched_switch_locked(void);
void sched_wake_locked(struct process *p, int reason);
int sched_wakeup_n_locked(uint64_t chan, uint32_t limit);
int sched_wakeup_locked(uint64_t chan); // Returns how many it woke
// Wake the first waiter on `chan` to run next on this hart (port calls): 0 if none waited, 1 if
// it was woken as usual, 2 if it was handed this hart
int sched_handoff_locked(uint64_t chan);
void sched_wakeup_io_locked(const void *chan);
void sched_deadline_locked(uint64_t deadline); // Interrupt at `deadline` at the latest
void sched_retime_locked(struct process *p);      // A sleeper's deadline changed
int sched_sleep_locked(uint64_t chan, uint64_t deadline, bool intr);

void arch_fp_save(uint64_t *fp);
void arch_fp_restore(const uint64_t *fp);

bool signal_pending_locked(struct process *p);
void signal_send_group_locked(struct proc_group *g, int sig, const struct ksiginfo *info);
// Queue the signal of a timer for thread `tid`, or for the process if `tid` is 0.
void signal_send_timer_locked(struct proc_group *g, int tid, struct sigqueued *q);
void signal_unqueue_locked(struct sigqueued *q);
void signal_discard_locked(struct sigpending *pending, uint64_t set);
// Take the first pending signal in `allowed`. Returns 0 if there is none.
int signal_dequeue_locked(struct process *p, uint64_t allowed, struct ksiginfo *info);
// Tell the parent that `p`'s process exited, stopped, or continued.
void signal_notify_parent_locked(struct process *p, int code, int status);

struct process *proc_find_locked(int tgid);
struct process *proc_find_thread_locked(const struct proc_group *g, int tid); // Live thread
void proc_reap_locked(void);
// Set (with proc_lock held) wherever a thread may become reapable, so that reaping, which
// scans every thread, runs only when there is something to reap
extern bool proc_reap_wanted;
void proc_free_released(void); // Free what reaping released: call without proc_lock
// A new thread's first code: finish the switch to it (sched_switch_locked() left proc_lock
// unlocked, interrupts off)
void sched_finish_first_switch(void);
// With proc_lock held: wait until `p` has fully switched away (the lock is dropped meanwhile)
void sched_wait_off_cpu_locked(struct process *p);
// Marks the stopped groups of the session that are not orphaned yet.
void signal_mark_stopped_groups_locked(int sid);
// Sends SIGHUP and SIGCONT to marked groups that are orphaned now, and clears the marks.
void signal_orphaned_groups_locked(void);
bool pgrp_in_session_locked(int pgid, int sid);

// ptrace (kernel/proc/ptrace.c)
struct ptrace_notice {
    struct ptrace_notice *next;
    int pid;
    int status;
};
// Stop the calling thread for its tracer until it is resumed. May not return if it is killed.
void ptrace_stop_locked(struct process *p, int status, int kind);
void ptrace_attach_child_locked(struct process *parent, struct process *child, uint64_t flags);
void ptrace_exit_locked(struct process *p, int status); // A traced thread exits
void ptrace_tracer_exit_locked(struct proc_group *g);    // Detach the tracees of an exiting process
int signal_send_thread_locked(struct process *p, int sig, const struct ksiginfo *info);
struct process *proc_find_task_locked(int tid); // Any live thread
