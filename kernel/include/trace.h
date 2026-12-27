// FILE: kernel/include/trace.h
// Kernel tracepoints. TRACE(event, a, b, c) costs one relaxed load and a predicted branch while
// tracing is off. When it is on, the record goes into the running hart's own ring (trace.c),
// which /dev/trace hands to user space. The record layout and the ioctls mirror
// user/include/vos_trace.h; change both together.

#pragma once

#include "common.h"

enum trace_event {
    TRACE_SWITCH = 1,
    TRACE_WAKE,
    TRACE_SYSCALL,
    TRACE_SYSRET,
    TRACE_FAULT,
    TRACE_NAME,
    TRACE_EXIT,
    TRACE_BLK_SUBMIT,
    TRACE_BLK_DONE,
    TRACE_NET_RX,
    TRACE_NET_TX,
    TRACE_INPUT_BATCH,
    TRACE_FB_SUBMIT,
    TRACE_FB_DONE,
    TRACE_EVENTS
};

struct trace_record {
    uint64_t ts;
    uint16_t event;
    uint16_t hart;
    uint32_t tid;
    uint64_t a, b, c;
};

#define TRACE_RING 32768 // records per hart (1.25 MiB), a power of two

extern uint32_t trace_mask; // bit N set: event N is recorded; 0: tracing is off

void trace_emit(int event, uint64_t a, uint64_t b, uint64_t c);

#define TRACE(event, a, b, c)                                                                  \
    do {                                                                                       \
        if (__builtin_expect(__atomic_load_n(&trace_mask, __ATOMIC_RELAXED) & (1U << (event)), 0)) \
            trace_emit((event), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c));                  \
    } while (0)

struct process;
void trace_name(const struct process *p); // A NAME record for p (call with proc_lock held)

struct vnode_ops;
const struct vnode_ops *trace_dev_ops(void);

// Lock statistics: spin_lock() reports each acquisition that had to wait, by lock name (locks
// of one name, such as every socket's, add up) and where the holder took it. Read with
// VOSTRACE_LOCKS.
void lock_contended(const char *name, uint64_t ticks, const void *holder);
