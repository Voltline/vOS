// FILE: kernel/fs/epoll.c
// epoll: interest lists of descriptors, checked whenever any pollable object changes.
//
// Items are linked both into their instance and into the open file they watch. When the last
// reference to that file is dropped, its items go away, as on Linux.
//
// Ready lists: when an item is polled, a poll table captures the wait channels its file's poll
// operation names (see proc.h), and the item subscribes to them. proc_wakeup_io() on one of them
// puts the item on its instance's ready list and wakes the instance, and a scan polls only the
// items on that list. A level-triggered item that is still ready goes back on the list; an
// edge-triggered one waits for the next wake-up. An item whose file names no channels (or more
// than fit) stays on the list for good and is polled by every scan, and its instance's waiters
// are woken by any pollable change; such an edge-triggered item reports readiness again only
// after the global poll generation has moved since its last report.

#include "epoll.h"
#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "syscall.h"
#include "vfs.h"

#define EP_NEVER     (~0UL) // Generation of an item that has never been reported
#define EP_MAX_DEPTH 4      // Nested instances, as Linux's EP_MAX_NESTS
#define EP_ITEM_SUBS 6      // Channels an item can follow (a tty names 4)
#define EP_BUCKETS   256
#define EP_BATCH     16     // Items a scan polls between taking the locks

struct eventpoll;
struct epitem;

struct ep_sub {
    uint64_t chan;
    struct epitem *it;
    struct ep_sub *next, *prev; // In the channel's hash bucket
    unsigned bucket;
};

struct epitem {
    struct eventpoll *ep;
    struct epitem *prev, *next; // In the instance, in scan order
    struct epitem *file_next;   // Among the items watching the same file
    struct file *file;          // Not referenced: the file removes its items when it goes
    int fd;
    uint32_t events;
    uint64_t data;
    uint64_t last_gen; // Edge-triggered: generation at the last report
    bool disabled;     // EPOLLONESHOT fired; EPOLL_CTL_MOD arms it again
    bool removed;
    int refs; // One for membership, one for each scan using it
    // Protected by rd_lock:
    struct epitem *rd_next, *rd_prev; // In the instance's ready list
    bool ready;                       // On it
    bool always;                      // Names no channels: on it for good
    int nsubs;
    struct ep_sub subs[EP_ITEM_SUBS];
};

struct eventpoll {
    struct vnode vn; // First, so that a vnode pointer is an instance pointer
    struct epitem *head, *tail;
    int count;
    struct epitem *rd_head, *rd_tail; // Protected by rd_lock
    int rd_count;
};

// One lock for all instances. It is never held while polling a file or closing one, so any
// lock may be held when taking it.
static struct spinlock ep_lock = SPINLOCK_INIT("epoll");
// Ready lists and subscriptions. A leaf: taken by wake-ups, with proc_lock held, and under
// ep_lock.
static struct spinlock rd_lock = SPINLOCK_INIT("epoll_ready");
static struct ep_sub *subq[EP_BUCKETS];
static int subs_total; // Lets wake-ups skip the lock while no item follows any channel

static unsigned sub_hash(uint64_t chan)
{
    return (unsigned)((chan * 0x9E3779B97F4A7C15ULL) >> 56);
}

static void ready_add_rd(struct epitem *it)
{
    struct eventpoll *ep = it->ep;
    if (it->ready || it->removed) {
        return;
    }
    it->ready = true;
    it->rd_next = NULL;
    it->rd_prev = ep->rd_tail;
    if (ep->rd_tail) {
        ep->rd_tail->rd_next = it;
    } else {
        ep->rd_head = it;
    }
    ep->rd_tail = it;
    ep->rd_count++;
}

// Back at the head: ready, but not reported for want of room, so first next time
static void ready_push_front_rd(struct epitem *it)
{
    struct eventpoll *ep = it->ep;
    if (it->ready || it->removed) {
        return;
    }
    it->ready = true;
    it->rd_prev = NULL;
    it->rd_next = ep->rd_head;
    if (ep->rd_head) {
        ep->rd_head->rd_prev = it;
    } else {
        ep->rd_tail = it;
    }
    ep->rd_head = it;
    ep->rd_count++;
}

static void ready_del_rd(struct epitem *it)
{
    struct eventpoll *ep = it->ep;
    if (!it->ready) {
        return;
    }
    if (it->rd_prev) {
        it->rd_prev->rd_next = it->rd_next;
    } else {
        ep->rd_head = it->rd_next;
    }
    if (it->rd_next) {
        it->rd_next->rd_prev = it->rd_prev;
    } else {
        ep->rd_tail = it->rd_prev;
    }
    it->ready = false;
    ep->rd_count--;
}

static void unsubscribe_rd(struct epitem *it)
{
    for (int i = 0; i < it->nsubs; i++) {
        struct ep_sub *sub = &it->subs[i];
        if (sub->prev) {
            sub->prev->next = sub->next;
        } else {
            subq[sub->bucket] = sub->next;
        }
        if (sub->next) {
            sub->next->prev = sub->prev;
        }
    }
    __atomic_fetch_sub(&subs_total, it->nsubs, __ATOMIC_RELAXED);
    it->nsubs = 0;
}

// Follow the channels that polling the item's file named. Returns whether they changed: a
// wake-up on a new channel may then have come too early, which the caller checks.
static bool subscribe_rd(struct epitem *it, const uint64_t *chans, int n)
{
    bool always = n <= 0; // None, too many, or a poll operation that names none
    if (always) {
        bool changed = !it->always;
        unsubscribe_rd(it);
        it->always = true;
        return changed;
    }
    bool same = !it->always && it->nsubs == n;
    for (int i = 0; same && i < n; i++) {
        same = it->subs[i].chan == chans[i];
    }
    if (same) {
        return false;
    }
    unsubscribe_rd(it);
    it->always = false;
    for (int i = 0; i < n; i++) {
        struct ep_sub *sub = &it->subs[i];
        sub->chan = chans[i];
        sub->it = it;
        sub->bucket = sub_hash(sub->chan);
        sub->prev = NULL;
        sub->next = subq[sub->bucket];
        if (sub->next) {
            sub->next->prev = sub;
        }
        subq[sub->bucket] = sub;
    }
    it->nsubs = n;
    __atomic_fetch_add(&subs_total, n, __ATOMIC_RELAXED);
    return true;
}

void epoll_wakeup_locked(uint64_t chan)
{
    if (!__atomic_load_n(&subs_total, __ATOMIC_RELAXED)) {
        return;
    }
    // Instances are woken after dropping rd_lock: waking one runs this again for the items of
    // instances that watch it.
    for (bool more = true; more;) {
        struct eventpoll *wake[8];
        int n = 0;
        more = false;
        spin_lock(&rd_lock);
        for (struct ep_sub *sub = subq[sub_hash(chan)]; sub; sub = sub->next) {
            struct epitem *it = sub->it;
            if (sub->chan != chan || it->ready || it->removed || it->disabled) {
                continue;
            }
            int k = 0;
            while (k < n && wake[k] != it->ep) {
                k++;
            }
            if (k == n) {
                if (n == 8) {
                    more = true;
                    break;
                }
                wake[n++] = it->ep;
            }
            ready_add_rd(it);
        }
        spin_unlock(&rd_lock);
        for (int i = 0; i < n; i++) {
            sched_wakeup_io_locked(wake[i]); // Only its address is used: it may be gone
        }
    }
}

static const struct vnode_ops epoll_ops;

static struct eventpoll *ep_of(struct vnode *vn)
{
    return (struct eventpoll *)(void *)vn;
}

bool epoll_is_instance(const struct vnode *vn)
{
    return vn->ops == &epoll_ops;
}

static void put_item_locked(struct epitem *it)
{
    if (--it->refs == 0) {
        kfree(it);
    }
}

static void unlink_item_locked(struct epitem *it)
{
    struct eventpoll *ep = it->ep;
    if (it->prev) {
        it->prev->next = it->next;
    } else {
        ep->head = it->next;
    }
    if (it->next) {
        it->next->prev = it->prev;
    } else {
        ep->tail = it->prev;
    }
    ep->count--;
    for (struct epitem **link = &it->file->epitems; *link; link = &(*link)->file_next) {
        if (*link == it) {
            *link = it->file_next;
            break;
        }
    }
    it->removed = true;
    spin_lock(&rd_lock);
    ready_del_rd(it);
    unsubscribe_rd(it);
    spin_unlock(&rd_lock);
    put_item_locked(it);
}

static void append_item_locked(struct eventpoll *ep, struct epitem *it)
{
    it->prev = ep->tail;
    it->next = NULL;
    if (ep->tail) {
        ep->tail->next = it;
    } else {
        ep->head = it;
    }
    ep->tail = it;
}

static struct epitem *find_item_locked(struct eventpoll *ep, const struct file *f, int fd)
{
    for (struct epitem *it = ep->head; it; it = it->next) {
        if (it->file == f && it->fd == fd) {
            return it;
        }
    }
    return NULL;
}

// Whether `target` reaches `ep` through nested instances, or nests deeper than allowed.
static bool creates_loop_locked(struct eventpoll *target, struct eventpoll *ep, int depth)
{
    if (target == ep || depth > EP_MAX_DEPTH) {
        return true;
    }
    for (struct epitem *it = target->head; it; it = it->next) {
        struct vnode *vn = it->file->vnode;
        if (epoll_is_instance(vn) && creates_loop_locked(ep_of(vn), ep, depth + 1)) {
            return true;
        }
    }
    return false;
}

void epoll_file_closed(struct file *f)
{
    spin_lock(&ep_lock);
    while (f->epitems) {
        unlink_item_locked(f->epitems);
    }
    spin_unlock(&ep_lock);
}

int epoll_ctl(struct file *epf, int op, int fd, struct file *target, const struct epoll_event *ev)
{
    struct eventpoll *ep = ep_of(epf->vnode);
    if (!epoll_is_instance(epf->vnode) || target == epf) {
        return -EINVAL;
    }
    enum vnode_type type = target->vnode->type;
    if (type == VNODE_FILE || type == VNODE_DIR) {
        return -EPERM; // Always ready, so Linux refuses them
    }
    uint32_t events = ev ? ev->events : 0;
    if ((events & EPOLLEXCLUSIVE) && (op != EPOLL_CTL_ADD ||
                                      (events & ~(EPOLLEXCLUSIVE | EPOLLIN | EPOLLOUT | EPOLLERR |
                                                  EPOLLHUP | EPOLLET | EPOLLWAKEUP)) ||
                                      epoll_is_instance(target->vnode))) {
        return -EINVAL;
    }
    struct epitem *fresh = op == EPOLL_CTL_ADD ? kzalloc(sizeof(*fresh)) : NULL;
    if (op == EPOLL_CTL_ADD && !fresh) {
        return -ENOMEM;
    }

    int err = 0;
    spin_lock(&ep_lock);
    struct epitem *it = find_item_locked(ep, target, fd);
    switch (op) {
    case EPOLL_CTL_ADD:
        if (it) {
            err = -EEXIST;
        } else if (epoll_is_instance(target->vnode) && creates_loop_locked(ep_of(target->vnode), ep, 1)) {
            err = -ELOOP;
        } else {
            it = fresh;
            fresh = NULL;
            it->ep = ep;
            it->file = target;
            it->fd = fd;
            it->events = events | EPOLLERR | EPOLLHUP;
            it->data = ev->data;
            it->last_gen = EP_NEVER;
            it->refs = 1;
            append_item_locked(ep, it);
            spin_lock(&rd_lock);
            ready_add_rd(it); // The first scan polls it and subscribes it
            spin_unlock(&rd_lock);
            it->file_next = target->epitems;
            __atomic_store_n(&target->epitems, it, __ATOMIC_RELEASE);
            ep->count++;
        }
        break;
    case EPOLL_CTL_MOD:
        if (!it) {
            err = -ENOENT;
        } else if (it->events & EPOLLEXCLUSIVE) {
            err = -EINVAL;
        } else {
            it->events = events | EPOLLERR | EPOLLHUP;
            it->data = ev->data;
            it->disabled = false;
            it->last_gen = EP_NEVER;
            spin_lock(&rd_lock);
            ready_add_rd(it);
            spin_unlock(&rd_lock);
        }
        break;
    case EPOLL_CTL_DEL:
        if (!it) {
            err = -ENOENT;
        } else {
            unlink_item_locked(it);
        }
        break;
    default:
        err = -EINVAL;
    }
    spin_unlock(&ep_lock);
    kfree(fresh);
    if (err == 0 && op != EPOLL_CTL_DEL) {
        proc_wakeup_io(ep); // Waiters check the new item
    }
    return err;
}

struct scan_entry {
    struct epitem *it;
    struct file *file; // Referenced
    uint32_t revents;
    int nchans; // The channels the poll named; 0 if it named none or too many
    uint64_t chans[EP_ITEM_SUBS];
};

// Report up to `max` ready items into `out`, or with `out` NULL only count whether any is ready
// (leaving them ready). Polls the items on the ready list as it was at the start, in batches.
static int scan(struct eventpoll *ep, struct epoll_event *out, int max)
{
    uint64_t gen = proc_poll_generation();
    struct poll_table *caller = poll_table_swap(NULL); // epoll_wait()'s, or poll()'s on this instance
    struct scan_entry entries[EP_BATCH];
    struct poll_table cap; // Captures one poll's channels
    int ready = 0;
    spin_lock(&ep_lock);
    spin_lock(&rd_lock);
    int budget = ep->rd_count;
    spin_unlock(&rd_lock);
    while (budget > 0 && ready < max) {
        int taken = 0;
        bool front[EP_BATCH] = {0};
        spin_lock(&rd_lock);
        while (taken < EP_BATCH && budget > 0 && ep->rd_head) {
            struct epitem *it = ep->rd_head;
            budget--;
            ready_del_rd(it); // A wake-up while it is polled puts it back
            struct file *f = it->disabled ? NULL : vfs_tryget(it->file);
            if (!f) {
                continue;
            }
            it->refs++;
            entries[taken].it = it;
            entries[taken].file = f;
            entries[taken].revents = it->events;
            taken++;
        }
        spin_unlock(&rd_lock);
        if (taken == 0) {
            break;
        }
        spin_unlock(&ep_lock);

        for (int i = 0; i < taken; i++) {
            struct scan_entry *e = &entries[i];
            uint32_t want = e->revents;
            cap.n = 0;
            cap.calls = 0;
            cap.complete = true;
            poll_table_swap(&cap);
            short mask = vfs_poll_events(e->file, (short)(want & 0xffff));
            poll_table_swap(NULL);
            e->revents = (uint16_t)mask & want;
            e->nchans = cap.complete && cap.n <= EP_ITEM_SUBS ? cap.n : 0;
            for (int k = 0; k < e->nchans; k++) {
                e->chans[k] = cap.subs[k].chan;
            }
        }

        spin_lock(&ep_lock);
        for (int i = 0; i < taken; i++) {
            struct epitem *it = entries[i].it;
            uint32_t rev = entries[i].revents;
            bool edge = it->events & EPOLLET;
            bool requeue = false;
            if (!it->removed) {
                spin_lock(&rd_lock);
                bool changed = subscribe_rd(it, entries[i].chans, entries[i].nchans);
                spin_unlock(&rd_lock);
                // A wake-up on a new channel before it was followed moved the generation
                requeue = changed && proc_poll_generation() != gen;
            }
            bool always = it->always;
            if (rev && !it->removed && !it->disabled && (!(edge && always) || it->last_gen != gen) && ready < max) {
                if (out) {
                    out[ready].events = rev;
                    out[ready].data = it->data;
                    it->last_gen = edge ? gen : it->last_gen;
                    it->disabled = (it->events & EPOLLONESHOT) != 0;
                    requeue = requeue || !edge; // Level-triggered: still ready, maybe
                } else {
                    requeue = true; // Only counted
                }
                ready++;
            } else if (rev && !it->removed && !it->disabled && ready >= max) {
                front[i] = true; // Not reported for want of room: first next time
            }
            if (always) {
                requeue = true;
                if (caller) {
                    caller->complete = false; // Any change may make it ready
                }
            }
            if (requeue && !front[i] && !it->removed && !it->disabled) {
                spin_lock(&rd_lock);
                ready_add_rd(it);
                spin_unlock(&rd_lock);
            }
        }
        spin_lock(&rd_lock);
        for (int i = taken - 1; i >= 0; i--) {
            if (front[i]) {
                ready_push_front_rd(entries[i].it);
            }
        }
        spin_unlock(&rd_lock);
        for (int i = 0; i < taken; i++) {
            put_item_locked(entries[i].it);
        }
        spin_unlock(&ep_lock);
        for (int i = 0; i < taken; i++) {
            vfs_close(entries[i].file);
        }
        spin_lock(&ep_lock);
    }
    spin_unlock(&ep_lock);
    poll_table_swap(caller);
    return ready;
}

int epoll_scan(struct file *epf, struct epoll_event *out, int max)
{
    poll_register(ep_of(epf->vnode)); // epoll_ctl() wakes waiters to check a new item
    return scan(ep_of(epf->vnode), out, max);
}

static short epoll_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    poll_register(ep_of(vn)); // A new item; the scan registers those of the items
    return scan(ep_of(vn), NULL, 1) > 0 ? (short)(events & POLLIN) : 0;
}

static void epoll_release(struct vnode *vn)
{
    struct eventpoll *ep = ep_of(vn);
    spin_lock(&ep_lock);
    while (ep->head) {
        unlink_item_locked(ep->head);
    }
    spin_unlock(&ep_lock);
    kfree(ep);
}

static ssize_t epoll_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn, (void)offset, (void)buf, (void)len, (void)flags;
    return -EINVAL;
}

static const struct vnode_ops epoll_ops = {
    .poll = epoll_poll,
    .read = epoll_read,
    .write = (ssize_t (*)(struct vnode *, size_t, const void *, size_t, int))epoll_read,
    .release = epoll_release,
};

struct file *epoll_create(void)
{
    static uint64_t next_ino = 1;
    struct eventpoll *ep = kzalloc(sizeof(*ep));
    if (!ep) {
        return NULL;
    }
    vnode_init(&ep->vn, 0600);
    ep->vn.type = VNODE_EVENT;
    ep->vn.dev = DEV_EVENT;
    ep->vn.ino = (1UL << 40) + __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    ep->vn.nlink = 1;
    ep->vn.ops = &epoll_ops;
    return vfs_file_from_vnode(&ep->vn, O_RDWR);
}
