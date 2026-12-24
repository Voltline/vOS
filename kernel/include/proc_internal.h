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
void sched_wakeup_locked(uint64_t chan);
void sched_wakeup_io_locked(const void *chan);
void sched_deadline_locked(uint64_t deadline); // Interrupt at `deadline` at the latest
int sched_sleep_locked(uint64_t chan, uint64_t deadline, bool intr);

void fp_save(uint64_t *fp);
void fp_restore(const uint64_t *fp);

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
// Marks the stopped groups of the session that are not orphaned yet.
void signal_mark_stopped_groups_locked(int sid);
// Sends SIGHUP and SIGCONT to marked groups that are orphaned now, and clears the marks.
void signal_orphaned_groups_locked(void);
bool pgrp_in_session_locked(int pgid, int sid);
