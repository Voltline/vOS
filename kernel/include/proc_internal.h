// FILE: kernel/include/proc_internal.h
// State shared by kernel/proc/{proc,sched,signal}.c

#pragma once

#include "proc.h"

// Lock order: tty / net / pipe / mutex locks -> proc_lock -> pmm / kheap.
extern struct process procs[PROC_MAX];
extern struct spinlock proc_lock;
extern int proc_last_pid;

void sched_switch_locked(void);
void sched_wake_locked(struct process *p, int reason);
void sched_wakeup_locked(uint64_t chan);
int sched_sleep_locked(uint64_t chan, uint64_t deadline, bool intr);

void fp_save(uint64_t *fp);
void fp_restore(const uint64_t *fp);

bool signal_pending_locked(struct process *p);
void signal_send_group_locked(struct proc_group *g, int sig, const struct ksiginfo *info);
// Tell the parent that `p`'s process exited, stopped, or continued.
void signal_notify_parent_locked(struct process *p, int code, int status);

struct process *proc_find_locked(int tgid);
void proc_reap_locked(void);
uint64_t signal_stopped_groups_locked(int sid);
void signal_orphaned_groups_locked(uint64_t stopped);
bool pgrp_in_session_locked(int pgid, int sid);
