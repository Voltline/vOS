// FILE: user/include/vos_wq.h
// Kernel workqueue interface (docs/workqueue.md). Mirrors kernel/include/workqueue.h.

#pragma once

#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SYS_wq_create 509
#define SYS_wq_ctl    510
#define SYS_wq_wait   511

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
    uint32_t reason;
    uint32_t running;
    uint32_t blocked;
    uint32_t parked;
    uint32_t target;
    uint32_t registered;
    uint64_t block_seq;
    uint64_t wake_seq;
};

static inline int wq_create(unsigned target_running, int flags)
{
    return (int)syscall(SYS_wq_create, (long)target_running, (long)flags);
}

static inline int wq_ctl(int fd, int op, unsigned long arg)
{
    return (int)syscall(SYS_wq_ctl, (long)fd, (long)op, (long)arg);
}

static inline int wq_wait(int fd, struct wq_event *ev, int flags, uint64_t timeout_ns)
{
    return (int)syscall(SYS_wq_wait, (long)fd, ev, (long)flags, timeout_ns);
}
