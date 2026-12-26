// FILE: kernel/include/epoll.h
// epoll instances

#pragma once

#include "common.h"

struct file;
struct vnode;

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define EPOLLIN        0x001U
#define EPOLLOUT       0x004U
#define EPOLLERR       0x008U
#define EPOLLHUP       0x010U
#define EPOLLRDHUP     0x2000U
#define EPOLLEXCLUSIVE (1U << 28)
#define EPOLLWAKEUP    (1U << 29)
#define EPOLLONESHOT   (1U << 30)
#define EPOLLET        (1U << 31)

// The RISC-V layout: unlike x86-64, the structure is not packed.
struct epoll_event {
    uint32_t events;
    uint64_t data;
};

struct file *epoll_create(void); // NULL when out of memory
bool epoll_is_instance(const struct vnode *vn);
// `target` is the open file of descriptor `fd`; `ev` may be NULL for EPOLL_CTL_DEL.
int epoll_ctl(struct file *epf, int op, int fd, struct file *target, const struct epoll_event *ev);
// Fills `out` with up to `max` ready items. Returns their number or a negative error.
int epoll_scan(struct file *epf, struct epoll_event *out, int max);
// proc_wakeup_io(chan) with proc_lock held: the items whose file named `chan` become ready
void epoll_wakeup_locked(uint64_t chan);
// The last reference to `f` is gone: remove the items watching it.
void epoll_file_closed(struct file *f);
