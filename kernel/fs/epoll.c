// FILE: kernel/fs/epoll.c
// epoll: interest lists of descriptors, checked whenever any pollable object changes.
//
// Items are linked both into their instance and into the open file they watch. When the last
// reference to that file is dropped, its items go away, as on Linux. A scan polls every item,
// and a waiter sleeps on the poll table the items' poll operations filled (see proc.h): woken by
// their channels, or, if one of them names none, by any change. An edge-triggered item reports
// readiness again only after
// the generation has moved since its last report, so it never misses an edge, though it may
// report one that another object caused.

#include "epoll.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "vfs.h"

#define EP_NEVER     (~0UL) // Generation of an item that has never been reported
#define EP_MAX_DEPTH 4      // Nested instances, as Linux's EP_MAX_NESTS

struct eventpoll;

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
};

struct eventpoll {
    struct vnode vn; // First, so that a vnode pointer is an instance pointer
    struct epitem *head, *tail;
    int count;
};

// One lock for all instances. It is never held while polling a file or closing one, so any
// lock may be held when taking it.
static struct spinlock ep_lock = SPINLOCK_INIT("epoll");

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
};

// Report up to `max` ready items into `out`, or with `out` NULL only count whether any is ready.
static int scan(struct eventpoll *ep, struct epoll_event *out, int max)
{
    uint64_t gen = proc_poll_generation();
    spin_lock(&ep_lock);
    int n = ep->count;
    struct scan_entry *entries = n ? kmalloc((size_t)n * sizeof(*entries)) : NULL;
    if (n && !entries) {
        spin_unlock(&ep_lock);
        return -ENOMEM;
    }
    int taken = 0;
    for (struct epitem *it = ep->head; it && taken < n; it = it->next) {
        struct file *f = it->disabled ? NULL : vfs_tryget(it->file);
        if (f) {
            it->refs++;
            entries[taken].it = it;
            entries[taken].file = f;
            entries[taken].revents = it->events;
            taken++;
        }
    }
    spin_unlock(&ep_lock);

    for (int i = 0; i < taken; i++) {
        uint32_t want = entries[i].revents;
        short mask = vfs_poll_events(entries[i].file, (short)(want & 0xffff));
        entries[i].revents = (uint16_t)mask & want;
    }

    int ready = 0;
    spin_lock(&ep_lock);
    for (int i = 0; i < taken; i++) {
        struct epitem *it = entries[i].it;
        bool edge = it->events & EPOLLET;
        if (entries[i].revents && !it->removed && !it->disabled && (!edge || it->last_gen != gen) &&
            ready < max) {
            if (out) {
                out[ready].events = entries[i].revents;
                out[ready].data = it->data;
                it->last_gen = edge ? gen : it->last_gen;
                it->disabled = (it->events & EPOLLONESHOT) != 0;
                // Level-triggered items go to the back, so that a small `max` reaches all of them.
                if (it != ep->tail) {
                    struct epitem *next = it->next;
                    next->prev = it->prev;
                    if (it->prev) {
                        it->prev->next = next;
                    } else {
                        ep->head = next;
                    }
                    append_item_locked(ep, it);
                }
            }
            ready++;
        }
        put_item_locked(it);
    }
    spin_unlock(&ep_lock);
    for (int i = 0; i < taken; i++) {
        vfs_close(entries[i].file);
    }
    kfree(entries);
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
