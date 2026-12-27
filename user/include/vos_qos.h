// FILE: user/include/vos_qos.h
// Per-thread QoS classes (docs/qos.md). Mirrors kernel/include/qos.h.

#pragma once

#include <sys/syscall.h>
#include <unistd.h>

#define SYS_qos_set 512
#define SYS_qos_get 513

// Ordered by importance. A thread that never set one is QOS_UNSPECIFIED and runs in the
// default band, as every Linux program does.
#define QOS_UNSPECIFIED      0
#define QOS_BACKGROUND       1
#define QOS_UTILITY          2
#define QOS_DEFAULT          3
#define QOS_USER_INITIATED   4
#define QOS_USER_INTERACTIVE 5

#define QOS_GET_REQUESTED 0 // The class set with qos_set()
#define QOS_GET_EFFECTIVE 1 // The class it runs in, raised by temporary overrides

// Set the class of thread `tid` (0: the calling thread). The caller must be root or own the
// thread's process, as for sched_setaffinity(). Returns 0, or -1 with errno set.
static inline int qos_set(int tid, int qos)
{
    return (int)syscall(SYS_qos_set, (long)tid, (long)qos);
}

// The class of thread `tid` (0: the calling thread), or -1 with errno set
static inline int qos_get(int tid, int which)
{
    return (int)syscall(SYS_qos_get, (long)tid, (long)which);
}

static inline const char *qos_class_name(int qos)
{
    static const char *const names[] = {
        "unspecified", "background", "utility", "default", "user-initiated", "user-interactive",
    };
    return qos >= 0 && qos <= QOS_USER_INTERACTIVE ? names[qos] : "?";
}
