// FILE: kernel/fs/eventfd.c
// Event descriptors: eventfd, timerfd, and signalfd

#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "syscall.h"
#include "timer.h"
#include "vfs.h"

#define EFD_SEMAPHORE 1
#define EFD_MAX       (~0UL - 1)

// All three kinds are protected by proc_lock, because timers and signals change them.
struct event {
    struct vnode vn; // First, so that a vnode pointer is an event pointer
    uint64_t count;  // eventfd: counter; timerfd: expirations that have not been read
    bool semaphore;
    int clock;
    struct ktimer timer;
    uint64_t mask; // signalfd: accepted signals
    // timerfd armed with TFD_TIMER_CANCEL_ON_SET: in `cancel_list`, and whether the clock was set
    struct event *cancel_next;
    bool cancel_on_set, canceled;
};

#define TFD_TIMER_CANCEL_ON_SET 2

static struct event *cancel_list; // Protected by proc_lock

static void cancel_unlink_locked(struct event *e)
{
    for (struct event **link = &cancel_list; *link; link = &(*link)->cancel_next) {
        if (*link == e) {
            *link = e->cancel_next;
            break;
        }
    }
    e->cancel_on_set = false;
}

void timerfd_clock_was_set_locked(void)
{
    for (struct event *e = cancel_list; e; e = e->cancel_next) {
        if (e->timer.expires != 0) {
            e->canceled = true;
            sched_wakeup_io_locked(e);
        }
    }
}

static struct event *event_of(struct vnode *vn)
{
    return (struct event *)(void *)vn;
}

static struct event *event_create(const struct vnode_ops *ops)
{
    static uint64_t next_ino = 1;
    struct event *e = (struct event *)kzalloc(sizeof(struct event));
    vnode_init(&e->vn, 0600);
    e->vn.type = VNODE_EVENT;
    e->vn.dev = DEV_EVENT;
    e->vn.ino = __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    e->vn.nlink = 1;
    e->vn.ops = ops;
    return e;
}

// Create a descriptor for `e`, or free it. EFD_*, TFD_*, and SFD_* flags equal the O_* flags.
static long event_open(struct event *e, int flags)
{
    struct file *f = vfs_file_from_vnode(&e->vn, O_RDWR | (flags & O_NONBLOCK));
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

static void event_release(struct vnode *vn)
{
    spin_lock(&proc_lock);
    timer_cancel_locked(&event_of(vn)->timer);
    if (event_of(vn)->cancel_on_set) {
        cancel_unlink_locked(event_of(vn));
    }
    spin_unlock(&proc_lock);
    kfree(vn);
}

// Wait for the event to change. Returns 0 to check it again.
static int event_wait_locked(const void *chan, int flags)
{
    if (flags & O_NONBLOCK) {
        return -EAGAIN;
    }
    return sched_sleep_locked((uint64_t)(uintptr_t)chan, 0, true) != 0 ? -ERESTARTSYS : 0;
}

// ===== eventfd and timerfd =====

static ssize_t counter_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct event *e = event_of(vn);
    if (len < sizeof(e->count)) {
        return -EINVAL;
    }
    int err = 0;
    spin_lock(&proc_lock);
    while (e->count == 0 && !e->canceled && err == 0) {
        err = event_wait_locked(e, flags);
    }
    if (err == 0 && e->canceled) {
        e->canceled = false;
        err = -ECANCELED;
    } else if (err == 0) {
        uint64_t value = e->semaphore ? 1 : e->count;
        e->count -= value;
        memcpy(buf, &value, sizeof(value));
        sched_wakeup_io_locked(e);
    }
    spin_unlock(&proc_lock);
    return err != 0 ? err : (ssize_t)sizeof(e->count);
}

static ssize_t eventfd_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)offset;
    struct event *e = event_of(vn);
    uint64_t value;
    if (len < sizeof(value)) {
        return -EINVAL;
    }
    memcpy(&value, buf, sizeof(value));
    if (value > EFD_MAX) {
        return -EINVAL;
    }
    int err = 0;
    spin_lock(&proc_lock);
    while (value > EFD_MAX - e->count && err == 0) {
        err = event_wait_locked(e, flags);
    }
    if (err == 0) {
        e->count += value;
        sched_wakeup_io_locked(e);
    }
    spin_unlock(&proc_lock);
    return err != 0 ? err : (ssize_t)sizeof(value);
}

static short counter_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct event *e = event_of(vn);
    poll_register(e);
    uint64_t count = __atomic_load_n(&e->count, __ATOMIC_ACQUIRE);
    int ready = (count > 0 || e->canceled ? POLLIN : 0) | (vn->ops->write && count < EFD_MAX ? POLLOUT : 0);
    return (short)(events & ready);
}

static const struct vnode_ops eventfd_ops = {
    .read = counter_read, .write = eventfd_write, .poll = counter_poll, .release = event_release,
};
static const struct vnode_ops timerfd_ops = {
    .read = counter_read, .poll = counter_poll, .release = event_release,
};

long sys_eventfd2(uint32_t count, int flags)
{
    if (flags & ~(EFD_SEMAPHORE | O_NONBLOCK | O_CLOEXEC)) {
        return -EINVAL;
    }
    struct event *e = event_create(&eventfd_ops);
    e->count = count;
    e->semaphore = (flags & EFD_SEMAPHORE) != 0;
    return event_open(e, flags);
}

static void timerfd_fire(struct ktimer *t, uint64_t count)
{
    struct event *e = (struct event *)t->arg;
    e->count += count;
    sched_wakeup_io_locked(e);
}

long sys_timerfd_create(int id, int flags)
{
    if ((flags & ~(O_NONBLOCK | O_CLOEXEC)) ||
        (id != CLOCK_REALTIME && id != CLOCK_MONOTONIC && id != CLOCK_BOOTTIME &&
         id != CLOCK_REALTIME_ALARM && id != CLOCK_BOOTTIME_ALARM)) {
        return -EINVAL;
    }
    struct event *e = event_create(&timerfd_ops);
    e->clock = id == CLOCK_REALTIME || id == CLOCK_REALTIME_ALARM ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    e->timer.fire = timerfd_fire;
    e->timer.arg = e;
    return event_open(e, flags);
}

static int get_timerfd(int fd, struct event **out)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    *out = event_of(f->vnode);
    return f->vnode->ops == &timerfd_ops ? 0 : -EINVAL;
}

long sys_timerfd_settime(int fd, int flags, vaddr_t new_va, vaddr_t old_va)
{
    struct event *e;
    uint64_t value;
    uint64_t interval;
    int err = (flags & ~(TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) ? -EINVAL : read_itimerspec(new_va, &value, &interval);
    if (err != 0 || (err = get_timerfd(fd, &e)) != 0) {
        return err;
    }
    spin_lock(&proc_lock);
    struct linux_itimerspec old = timer_get_locked(&e->timer);
    e->count = 0;
    e->canceled = false;
    if (e->cancel_on_set) {
        cancel_unlink_locked(e);
    }
    // Only absolute wall-clock timers can be cancelled, as on Linux.
    if ((flags & TFD_TIMER_CANCEL_ON_SET) && (flags & TIMER_ABSTIME) && e->clock == CLOCK_REALTIME) {
        e->cancel_on_set = true;
        e->cancel_next = cancel_list;
        cancel_list = e;
    }
    timer_set_locked(&e->timer, e->clock, (flags & TIMER_ABSTIME) != 0, value, interval);
    spin_unlock(&proc_lock);
    return old_va == 0 || copy_to_user(proc_current()->root_pt, old_va, &old, sizeof(old)) ? 0 : -EFAULT;
}

long sys_timerfd_gettime(int fd, vaddr_t cur_va)
{
    struct event *e;
    int err = get_timerfd(fd, &e);
    if (err != 0) {
        return err;
    }
    spin_lock(&proc_lock);
    struct linux_itimerspec cur = timer_get_locked(&e->timer);
    spin_unlock(&proc_lock);
    return copy_to_user(proc_current()->root_pt, cur_va, &cur, sizeof(cur)) ? 0 : -EFAULT;
}

// ===== signalfd =====

struct signalfd_siginfo {
    uint32_t signo;
    int32_t err;
    int32_t code;
    uint32_t pid;
    uint32_t uid;
    int32_t fd;
    uint32_t tid; // Timer ID
    uint32_t band;
    uint32_t overrun;
    uint32_t trapno;
    int32_t status;
    int32_t int_value;
    uint64_t ptr_value;
    uint64_t utime;
    uint64_t stime;
    uint64_t addr;
    uint8_t pad[48];
};

static struct signalfd_siginfo to_signalfd(int sig, const struct ksiginfo *info)
{
    bool timer = info->code == SI_TIMER;
    return (struct signalfd_siginfo){
        .signo = (uint32_t)sig,
        .code = info->code,
        .pid = timer ? 0 : (uint32_t)info->pid,
        .uid = timer ? 0 : info->uid,
        .tid = timer ? (uint32_t)info->pid : 0,
        .overrun = timer ? info->uid : 0,
        .status = info->status,
        .int_value = (int32_t)info->value,
        .ptr_value = info->value,
        .addr = info->addr,
    };
}

// Reads the pending signals of the caller, which is not necessarily the process that created `vn`.
static ssize_t signalfd_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct event *e = event_of(vn);
    struct process *p = proc_current();
    struct signalfd_siginfo *out = (struct signalfd_siginfo *)buf;
    size_t max = len / sizeof(*out);
    if (max == 0) {
        return -EINVAL;
    }
    size_t n = 0;
    int err = 0;
    spin_lock(&proc_lock);
    while (n < max && err == 0) {
        struct ksiginfo info;
        int sig = signal_dequeue_locked(p, e->mask, &info);
        if (sig != 0) {
            out[n++] = to_signalfd(sig, &info);
        } else if (n > 0) {
            break;
        } else {
            err = event_wait_locked(&p->group->pending, flags);
        }
    }
    spin_unlock(&proc_lock);
    return n > 0 ? (ssize_t)(n * sizeof(*out)) : err;
}

static short signalfd_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct process *p = proc_current();
    poll_register(&p->group->pending); // Every signal sent wakes it
    spin_lock(&proc_lock);
    bool ready = ((p->pending.set | p->group->pending.set) & event_of(vn)->mask) != 0;
    spin_unlock(&proc_lock);
    return ready ? (short)(events & POLLIN) : 0;
}

static const struct vnode_ops signalfd_ops = {
    .read = signalfd_read, .poll = signalfd_poll, .release = event_release,
};

long sys_signalfd4(int fd, vaddr_t mask_va, size_t mask_size, int flags)
{
    uint64_t mask;
    if ((flags & ~(O_NONBLOCK | O_CLOEXEC)) || mask_size != sizeof(mask)) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    if (!copy_from_user(p->root_pt, &mask, mask_va, sizeof(mask))) {
        return -EFAULT;
    }
    mask &= ~SIG_UNMASKABLE;
    if (fd == -1) {
        struct event *e = event_create(&signalfd_ops);
        e->mask = mask;
        return event_open(e, flags);
    }
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->ops != &signalfd_ops) {
        return -EINVAL;
    }
    spin_lock(&proc_lock);
    event_of(f->vnode)->mask = mask;
    sched_wakeup_io_locked(&p->group->pending);
    spin_unlock(&proc_lock);
    return fd;
}
