// FILE: kernel/include/qos.h
// Per-thread quality-of-service classes (Phase 27 decision 2, docs/qos.md)
//
// A thread's QoS class picks its band: the bands share each hart by fixed weights, and a
// thread's nice value only divides its own band's share among the band's threads, so no nice
// value can move a thread past another band. Real-time threads stay outside the bands.

#pragma once

#include "common.h"

// Ordered by importance, so the larger of two classes is the more important one. The numbers
// are the ABI of qos_set() and qos_get() (user/include/vos_qos.h).
#define QOS_UNSPECIFIED      0 // Never set: runs in the default band (every Linux program)
#define QOS_BACKGROUND       1 // Work the user does not see: indexing, backups, prefetching
#define QOS_UTILITY          2 // Long work the user knows about: a download, an export
#define QOS_DEFAULT          3
#define QOS_USER_INITIATED   4 // Work the user is waiting for: opening a document
#define QOS_USER_INTERACTIVE 5 // The UI: drawing, input, animation
#define QOS_CLASSES          6
#define QOS_BANDS            5 // One per class but QOS_UNSPECIFIED, which shares QOS_DEFAULT's

// The band of a class, 0 (background) to QOS_BANDS - 1 (user-interactive)
static inline int qos_band(int qos)
{
    return qos <= QOS_UNSPECIFIED ? QOS_DEFAULT - 1 : qos - 1;
}

// qos_get() selectors
#define QOS_GET_REQUESTED 0 // As set by qos_set() (QOS_UNSPECIFIED if never set)
#define QOS_GET_EFFECTIVE 1 // Raised by the overrides in force, and never QOS_UNSPECIFIED

struct process;

const char *qos_name(int qos);

// Kernel interface. All take proc_lock themselves, except the _locked ones, which need it held;
// none sleeps, so they may be called from any context that may take proc_lock. Changing a
// thread's class or nice value costs O(1) unless its band changes while it waits in a run
// queue, which requeues it (O(queue length)).
void sched_set_qos_locked(struct process *p, int qos);
int sched_qos_effective(const struct process *p); // Unlocked read: a snapshot
// Temporary raises: while one or more overrides of class `qos` are in force, the thread runs in
// at least that class. Overrides are counted per class, so they nest and may come from several
// sources (port requests, futex waiters); each add must be matched by one remove of the same
// class. Overrides do not survive fork() or execve() and are dropped when the thread exits.
void sched_qos_override_add_locked(struct process *p, int qos);
void sched_qos_override_remove_locked(struct process *p, int qos);
void sched_qos_override_add(struct process *p, int qos);
void sched_qos_override_remove(struct process *p, int qos);
// The thread's nice value, -20 to 19, which weighs it within its band
void sched_set_nice_locked(struct process *p, int nice);

// System calls (tid 0: the caller)
long proc_qos_set(int tid, int qos);
long proc_qos_get(int tid, int which);
