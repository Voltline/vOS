// FILE: user/include/vos_trace.h
// The kernel trace device, /dev/trace (root only). The kernel keeps the same definitions in
// kernel/include/trace.h; change both together.
//
// Each hart writes records into its own ring, which keeps the newest VOSTRACE_RING records.
// Use: VOSTRACE_START, run the workload, VOSTRACE_STOP, then VOSTRACE_INFO to learn how many
// records there are and VOSTRACE_READ to copy them out. Records of one hart come oldest first;
// merge the harts by timestamp. `vtrace` does all of this and writes Chrome trace JSON.

#pragma once

#include <stdint.h>

enum vos_trace_event {
    VOSTRACE_SWITCH = 1,   // tid: previous thread; a: next tid; b: next tgid; c: previous state (0 still runnable)
    VOSTRACE_WAKE,         // tid: waker; a: woken tid; b: woken tgid; c: wake reason
    VOSTRACE_SYSCALL,      // tid: caller; a: system call number; b: first argument
    VOSTRACE_SYSRET,       // tid: caller; a: system call number; b: return value
    VOSTRACE_FAULT,        // tid: faulting thread; a: address; b: access (1 read, 2 write, 4 exec); c: result (0, or the signal)
    VOSTRACE_NAME,         // tid: thread; a: tgid; b, c: the program name, 16 bytes, NUL-padded
    VOSTRACE_EXIT,         // tid: exiting thread; a: tgid; b: wait status
    VOSTRACE_BLK_SUBMIT,   // a: first sector; b: sectors; c: 1 write, 0 read
    VOSTRACE_BLK_DONE,     // a: first sector; b: status (0 ok)
    VOSTRACE_NET_RX,       // a: frame bytes
    VOSTRACE_NET_TX,       // a: frame bytes
    VOSTRACE_INPUT_BATCH,  // No key codes, positions or values
    VOSTRACE_FB_SUBMIT,    // a: flush sequence, b: width, c: height
    VOSTRACE_FB_DONE,      // a: completed sequence
    VOSTRACE_EVENTS        // one past the last event
};

struct vos_trace_record {
    uint64_t ts;       // nanoseconds since boot (CLOCK_MONOTONIC)
    uint16_t event;    // enum vos_trace_event
    uint16_t hart;
    uint32_t tid;      // the running thread (0: idle or interrupt with nobody running)
    uint64_t a, b, c;
};

#define VOSTRACE_RING     32768  // records per hart
#define VOSTRACE_MAX_HARTS 8

struct vos_trace_info {
    uint32_t version;                      // 1
    uint32_t harts;                        // harts online
    uint32_t ring;                         // VOSTRACE_RING
    uint32_t on;                           // 1 while recording
    uint64_t now;                          // the clock of `ts`, now
    uint64_t records[VOSTRACE_MAX_HARTS];  // records each hart holds now (at most `ring`)
    uint64_t lost[VOSTRACE_MAX_HARTS];     // older records each hart overwrote
};

struct vos_trace_read {
    uint64_t buf;      // struct vos_trace_record *
    uint64_t max;      // capacity in records
};

#define VOSTRACE_START 0x5480UL // arg: event mask (bit N enables event N; 0 means all); clears the rings
#define VOSTRACE_STOP  0x5481UL
#define VOSTRACE_INFO  0x5482UL // arg: struct vos_trace_info * (out)
#define VOSTRACE_READ  0x5483UL // arg: struct vos_trace_read *; returns the records copied
#define VOSTRACE_LOCKS 0x5484UL // arg: struct vos_trace_read * of vos_trace_lock; returns how many

// Lock statistics since boot: spin locks that had to wait, added up by lock name and where the
// holder had taken the lock
struct vos_trace_lock {
    char name[24];
    uint64_t count;   // acquisitions that waited
    uint64_t wait_ns; // time spent waiting, in all
    uint64_t max_ns;  // the longest wait
    uint64_t holder;  // kernel address where the holder had taken the lock
};
