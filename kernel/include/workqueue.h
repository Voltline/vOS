// FILE: kernel/include/workqueue.h
// Kernel workqueue: block/wake notices and automatic concurrency wakeups for user-space thread pools.

#pragma once

#include "kernel.h"

#define WQ_NONBLOCK 0x1
#define WQ_CLOEXEC  0x2

#define WQ_CTL_REGISTER   1
#define WQ_CTL_UNREGISTER 2
#define WQ_CTL_SET_TARGET 3
#define WQ_CTL_WAKE       4
#define WQ_CTL_STAT       5

#define WQ_WAIT_PARK  0x4
#define WQ_WAIT_EVENT 0x8

#define WQ_WAKE_WORK        1U
#define WQ_WAKE_CONCURRENCY 2U
#define WQ_WAKE_CLOSED      3U

#define WQ_EV_BLOCK  0x1U
#define WQ_EV_WAKE   0x2U
#define WQ_EV_CLOSED 0x4U

struct wq_event {
    uint32_t reason;     // WQ_WAKE_* (park mode) or WQ_EV_* mask (event/read mode)
    uint32_t running;
    uint32_t blocked;
    uint32_t parked;
    uint32_t target;
    uint32_t registered;
    uint64_t block_seq;
    uint64_t wake_seq;
};

struct process;

extern uint32_t wq_active_workers;

void wq_on_block_locked(struct process *p, uint64_t chan);
void wq_on_wake_locked(struct process *p);
void wq_task_exit(struct process *p);
long sys_wq(long nr, const uint64_t a[6]);
