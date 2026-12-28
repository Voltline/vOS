// FILE: kernel/proc/workqueue.c
// Kernel workqueue: tracks registered pool worker threads across block/wake transitions,
// wakes parked spare workers when running count drops below target, and emits pollable/readable
// block/wake events for user-space pool managers (Phase 27 N4b).
//
// All workqueue state and the global worker table are guarded strictly by proc_lock (no nested
// locks, no allocations under proc_lock, and zero fields added to struct process).

#include "proc_internal.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "vfs.h"
#include "workqueue.h"

#define WQ_MAX_WORKERS 256U
// The table is the whole system's. One process may hold only a share of it, so that a program with
// many threads cannot keep every other program (the pools of vLang's spawn among them) from
// registering a worker. A pool's target is the hart count, and the kernel supports 8 harts.
#define WQ_MAX_PER_PROC 32U

enum wq_worker_state {
    WQW_UNUSED = 0,
    WQW_RUNNING = 1,
    WQW_BLOCKED = 2,
    WQW_PARKED = 3,
};

struct workqueue {
    struct vnode vn; // First member so vnode == workqueue
    uint32_t target;
    uint32_t registered;
    uint32_t running;
    uint32_t blocked;
    uint32_t parked;
    uint32_t work_credits;
    uint32_t concurrency_wakes;
    uint32_t pending_events;
    uint64_t block_seq;
    uint64_t wake_seq;
    bool closing;
    int park_chan;
    int ev_chan;
};

struct wq_worker {
    struct wq_worker *next;
    int tid;
    int tgid; // Whose share this slot is
    uint8_t state;
    struct workqueue *wq;
};

uint32_t wq_active_workers = 0;

static struct wq_worker wq_workers[WQ_MAX_WORKERS];

// Every sleep/wake looks here when any worker exists, including sleeps
// of unrelated processes. Only registration needs to search for a free slot.
static struct wq_worker *by_tid[WQ_MAX_WORKERS];

static struct wq_worker *wq_find_worker_locked(int tid)
{
    for (struct wq_worker *w = by_tid[(uint32_t)tid % WQ_MAX_WORKERS]; w; w = w->next) {
        if (w->tid == tid) return w;
    }
    return NULL;
}

// Slots this process holds (proc_lock held)
static uint32_t wq_worker_count_locked(int tgid)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < WQ_MAX_WORKERS; i++) {
        if (wq_workers[i].state != WQW_UNUSED && wq_workers[i].tgid == tgid) {
            n++;
        }
    }
    return n;
}

// Called with proc_lock held.
static struct wq_worker *wq_alloc_worker_locked(void)
{
    for (uint32_t i = 0; i < WQ_MAX_WORKERS; i++) {
        if (wq_workers[i].state == WQW_UNUSED) {
            return &wq_workers[i];
        }
    }
    return NULL;
}

// Called with proc_lock held.
static void wq_snapshot_locked(const struct workqueue *wq, uint32_t reason, struct wq_event *ev)
{
    ev->reason = reason;
    ev->running = wq->running;
    ev->blocked = wq->blocked;
    ev->parked = wq->parked;
    ev->target = wq->target;
    ev->registered = wq->registered;
    ev->block_seq = wq->block_seq;
    ev->wake_seq = wq->wake_seq;
}

// Called with proc_lock held.
static void wq_dec_state_locked(struct workqueue *wq, uint8_t state)
{
    if (state == WQW_RUNNING && wq->running > 0) {
        wq->running--;
    } else if (state == WQW_BLOCKED && wq->blocked > 0) {
        wq->blocked--;
    } else if (state == WQW_PARKED && wq->parked > 0) {
        wq->parked--;
    }
}

// Called with proc_lock held.
static void wq_unregister_locked(struct wq_worker *w)
{
    struct workqueue *wq = w->wq;
    wq_dec_state_locked(wq, w->state);
    if (wq->registered > 0) {
        wq->registered--;
    }
    struct wq_worker **link = &by_tid[(uint32_t)w->tid % WQ_MAX_WORKERS];
    while (*link != w) link = &(*link)->next;
    *link = w->next;
    w->next = NULL;
    w->tid = 0;
    w->tgid = 0;
    w->state = WQW_UNUSED;
    w->wq = NULL;
    __atomic_sub_fetch(&wq_active_workers, 1, __ATOMIC_RELEASE);
}

// Called with proc_lock held from sched_sleep_locked() right after p->state = PROC_SLEEPING.
void wq_on_block_locked(struct process *p, uint64_t chan)
{
    struct wq_worker *w = wq_find_worker_locked(p->pid);
    if (!w || w->state != WQW_RUNNING) {
        return;
    }
    struct workqueue *wq = w->wq;
    if (chan == (uint64_t)(uintptr_t)&wq->park_chan) {
        return;
    }
    w->state = WQW_BLOCKED;
    if (wq->running > 0) {
        wq->running--;
    }
    wq->blocked++;
    wq->block_seq++;
    wq->pending_events |= WQ_EV_BLOCK;
    if (!wq->closing && wq->running < wq->target && wq->parked > 0) {
        wq->concurrency_wakes++;
        sched_wakeup_n_locked((uint64_t)(uintptr_t)&wq->park_chan, 1);
    }
    sched_wakeup_io_locked(&wq->ev_chan);
}

// Called with proc_lock held from sched_wake_locked() right after p->state = PROC_RUNNABLE.
void wq_on_wake_locked(struct process *p)
{
    struct wq_worker *w = wq_find_worker_locked(p->pid);
    if (!w || w->state != WQW_BLOCKED) {
        return;
    }
    struct workqueue *wq = w->wq;
    w->state = WQW_RUNNING;
    if (wq->blocked > 0) {
        wq->blocked--;
    }
    wq->running++;
    wq->wake_seq++;
    wq->pending_events |= WQ_EV_WAKE;
    sched_wakeup_io_locked(&wq->ev_chan);
}

void wq_task_exit(struct process *p)
{
    if (__atomic_load_n(&wq_active_workers, __ATOMIC_RELAXED) == 0) {
        return;
    }
    spin_lock(&proc_lock);
    struct wq_worker *w = wq_find_worker_locked(p->pid);
    if (w) {
        struct workqueue *wq = w->wq;
        wq_unregister_locked(w);
        if (!wq->closing && wq->running < wq->target && wq->parked > 0) {
            wq->concurrency_wakes++;
            sched_wakeup_n_locked((uint64_t)(uintptr_t)&wq->park_chan, 1);
        }
        sched_wakeup_io_locked(&wq->ev_chan);
    }
    spin_unlock(&proc_lock);
}

// ===== VFS hooks =====

static const struct vnode_ops wq_ops;

static struct workqueue *wq_from_fd(int fd, struct file **out_file)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f || !f->vnode || f->vnode->ops != &wq_ops) {
        return NULL;
    }
    if (out_file) {
        *out_file = f;
    }
    return (struct workqueue *)(void *)f->vnode;
}

static short wq_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct workqueue *wq = (struct workqueue *)(void *)vn;
    short revents = 0;
    poll_register(&wq->ev_chan);
    spin_lock(&proc_lock);
    if (wq->pending_events != 0 || wq->closing) {
        revents |= (short)(events & POLLIN);
    }
    spin_unlock(&proc_lock);
    return revents;
}

static ssize_t wq_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct workqueue *wq = (struct workqueue *)(void *)vn;
    if (len < sizeof(struct wq_event)) {
        return -EINVAL;
    }
    struct wq_event ev;
    spin_lock(&proc_lock);
    while (!wq->closing && wq->pending_events == 0) {
        if (flags & O_NONBLOCK) {
            spin_unlock(&proc_lock);
            return -EAGAIN;
        }
        int rc = sched_sleep_locked((uint64_t)(uintptr_t)&wq->ev_chan, 0, true);
        if (rc != 0) {
            spin_unlock(&proc_lock);
            return rc;
        }
    }
    uint32_t reason = wq->pending_events;
    if (wq->closing) {
        reason |= WQ_EV_CLOSED;
    }
    wq->pending_events = 0;
    wq_snapshot_locked(wq, reason, &ev);
    spin_unlock(&proc_lock);
    memcpy(buf, &ev, sizeof(ev));
    return (ssize_t)sizeof(ev);
}

static void wq_release(struct vnode *vn)
{
    struct workqueue *wq = (struct workqueue *)(void *)vn;
    spin_lock(&proc_lock);
    wq->closing = true;
    for (uint32_t i = 0; i < WQ_MAX_WORKERS; i++) {
        if (wq_workers[i].state != WQW_UNUSED && wq_workers[i].wq == wq) {
            wq_unregister_locked(&wq_workers[i]);
        }
    }
    sched_wakeup_locked((uint64_t)(uintptr_t)&wq->park_chan);
    sched_wakeup_io_locked(&wq->ev_chan);
    spin_unlock(&proc_lock);
    kfree(wq);
}

static const struct vnode_ops wq_ops = {
    .read = wq_read,
    .poll = wq_poll,
    .release = wq_release,
};

// ===== Syscalls =====

static long sys_wq_create_impl(uint32_t target, int flags)
{
    if (flags & ~(WQ_NONBLOCK | WQ_CLOEXEC)) {
        return -EINVAL;
    }
    struct workqueue *wq = (struct workqueue *)kzalloc(sizeof(*wq));
    if (!wq) {
        return -ENOMEM;
    }
    vnode_init(&wq->vn, 0600);
    wq->vn.type = VNODE_EVENT;
    wq->vn.dev = DEV_EVENT;
    static uint64_t next_ino = 1;
    wq->vn.ino = __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    wq->vn.nlink = 1;
    wq->vn.ops = &wq_ops;
    wq->target = target == 0 ? 1U : target;

    struct file *f = vfs_file_from_vnode(&wq->vn, O_RDONLY | ((flags & WQ_NONBLOCK) ? O_NONBLOCK : 0));
    if (!f) {
        kfree(wq);
        return -ENOMEM;
    }
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & WQ_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
        return fd;
    }
    return fd;
}

static long sys_wq_ctl_impl(int fd, int op, uint64_t arg)
{
    struct workqueue *wq = wq_from_fd(fd, NULL);
    if (!wq) {
        return -EBADF;
    }
    int tid = proc_current()->pid;

    if (op == WQ_CTL_STAT) {
        struct wq_event ev;
        spin_lock(&proc_lock);
        wq_snapshot_locked(wq, wq->pending_events, &ev);
        spin_unlock(&proc_lock);
        if (!copy_to_user(proc_current()->root_pt, (vaddr_t)arg, &ev, sizeof(ev))) {
            return -EFAULT;
        }
        return 0;
    }

    long ret = 0;
    spin_lock(&proc_lock);
    switch (op) {
    case WQ_CTL_REGISTER: {
        struct wq_worker *w = wq_find_worker_locked(tid);
        if (w) {
            if (w->wq == wq) {
                ret = 0;
                break;
            }
            wq_unregister_locked(w);
        } else {
            if (wq_worker_count_locked(proc_current()->tgid) >= WQ_MAX_PER_PROC) {
                ret = -EAGAIN; // This process holds its share of the table already
                break;
            }
            w = wq_alloc_worker_locked();
            if (!w) {
                ret = -ENOSPC;
                break;
            }
        }
        struct wq_worker **head = &by_tid[(uint32_t)tid % WQ_MAX_WORKERS];
        w->next = *head;
        *head = w;
        w->tid = tid;
        w->tgid = proc_current()->tgid;
        w->state = WQW_RUNNING;
        w->wq = wq;
        wq->registered++;
        wq->running++;
        __atomic_add_fetch(&wq_active_workers, 1, __ATOMIC_RELEASE);
        break;
    }
    case WQ_CTL_UNREGISTER: {
        struct wq_worker *w = wq_find_worker_locked(tid);
        if (!w || w->wq != wq) {
            ret = -ENOENT;
            break;
        }
        wq_unregister_locked(w);
        break;
    }
    case WQ_CTL_SET_TARGET: {
        uint32_t t = (uint32_t)arg;
        if (t == 0) {
            ret = -EINVAL;
            break;
        }
        wq->target = t;
        if (!wq->closing && wq->running < wq->target && wq->parked > 0) {
            uint32_t need = wq->target - wq->running;
            if (need > wq->parked) {
                need = wq->parked;
            }
            wq->concurrency_wakes += need;
            sched_wakeup_n_locked((uint64_t)(uintptr_t)&wq->park_chan, need);
        }
        break;
    }
    case WQ_CTL_WAKE: {
        uint32_t n = (uint32_t)arg;
        if (n == 0) {
            n = 1;
        }
        if (n > ~0U - wq->work_credits) n = ~0U - wq->work_credits;
        wq->work_credits += n;
        sched_wakeup_n_locked((uint64_t)(uintptr_t)&wq->park_chan, n);
        break;
    }
    default:
        ret = -EINVAL;
        break;
    }
    spin_unlock(&proc_lock);
    return ret;
}

static long sys_wq_wait_impl(int fd, vaddr_t out_va, int flags, uint64_t timeout_ns)
{
    if (flags & ~(WQ_NONBLOCK | WQ_WAIT_PARK | WQ_WAIT_EVENT)) {
        return -EINVAL;
    }
    struct file *f = NULL;
    struct workqueue *wq = wq_from_fd(fd, &f);
    if (!wq) {
        return -EBADF;
    }
    bool nonblock = (flags & WQ_NONBLOCK) != 0 ||
                    (__atomic_load_n(&f->flags, __ATOMIC_RELAXED) & O_NONBLOCK) != 0;
    uint64_t deadline = timeout_ns == 0 ? 0 : monotonic_ns() + timeout_ns;
    int tid = proc_current()->pid;
    struct wq_event ev;
    int rc = 0;

    spin_lock(&proc_lock);
    struct wq_worker *w = wq_find_worker_locked(tid);
    bool park_mode = (flags & WQ_WAIT_EVENT) == 0 &&
                     ((flags & WQ_WAIT_PARK) != 0 || (w && w->wq == wq));

    if (park_mode) {
        if (!w || w->wq != wq) {
            spin_unlock(&proc_lock);
            return -EINVAL;
        }
        if (w->state == WQW_RUNNING) {
            w->state = WQW_PARKED;
            if (wq->running > 0) {
                wq->running--;
            }
            wq->parked++;
        }
        while (!wq->closing && wq->work_credits == 0 && wq->concurrency_wakes == 0) {
            if (nonblock) {
                rc = -EAGAIN;
                break;
            }
            rc = sched_sleep_locked((uint64_t)(uintptr_t)&wq->park_chan, deadline, true);
            if (rc != 0) {
                break;
            }
        }
        uint32_t reason = 0;
        if (rc == 0) {
            if (wq->closing) {
                reason = WQ_WAKE_CLOSED;
            } else if (wq->work_credits > 0) {
                wq->work_credits--;
                reason = WQ_WAKE_WORK;
            } else if (wq->concurrency_wakes > 0) {
                wq->concurrency_wakes--;
                reason = WQ_WAKE_CONCURRENCY;
            }
        }
        if (w->state == WQW_PARKED) {
            w->state = WQW_RUNNING;
            if (wq->parked > 0) {
                wq->parked--;
            }
            wq->running++;
        }
        wq_snapshot_locked(wq, reason, &ev);
    } else {
        while (!wq->closing && wq->pending_events == 0) {
            if (nonblock) {
                rc = -EAGAIN;
                break;
            }
            rc = sched_sleep_locked((uint64_t)(uintptr_t)&wq->ev_chan, deadline, true);
            if (rc != 0) {
                break;
            }
        }
        if (rc == 0) {
            uint32_t reason = wq->pending_events;
            if (wq->closing) {
                reason |= WQ_EV_CLOSED;
            }
            wq->pending_events = 0;
            wq_snapshot_locked(wq, reason, &ev);
        }
    }
    spin_unlock(&proc_lock);

    if (rc != 0) {
        return rc;
    }
    if (out_va != 0 && !copy_to_user(proc_current()->root_pt, out_va, &ev, sizeof(ev))) {
        return -EFAULT;
    }
    return 0;
}

long sys_wq(long nr, const uint64_t a[6])
{
    switch (nr) {
    case SYS_wq_create:
        return sys_wq_create_impl((uint32_t)a[0], (int)a[1]);
    case SYS_wq_ctl:
        return sys_wq_ctl_impl((int)a[0], (int)a[1], a[2]);
    case SYS_wq_wait:
        return sys_wq_wait_impl((int)a[0], (vaddr_t)a[1], (int)a[2], a[3]);
    default:
        return -ENOSYS;
    }
}
