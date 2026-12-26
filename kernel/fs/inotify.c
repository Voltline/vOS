// FILE: kernel/fs/inotify.c
// inotify: watches on files and directories that report changes through a descriptor.
//
// A watch does not hold a reference to its vnode. Linked vnodes stay in memory anyway, and
// the VFS calls inotify_vnode_gone() before it frees one, which ends the watches on it.
// Everything here is protected by proc_lock, like the other event descriptors.

#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "syscall.h"
#include "vfs.h"

#define IN_IGNORED     0x00008000
#define IN_Q_OVERFLOW  0x00004000
#define IN_ONLYDIR     0x01000000
#define IN_DONT_FOLLOW 0x02000000
#define IN_EXCL_UNLINK 0x04000000
#define IN_MASK_CREATE 0x10000000
#define IN_MASK_ADD    0x20000000
#define IN_ONESHOT     0x80000000
#define IN_ALL_EVENTS  0x00000fff
#define IN_QUEUE_MAX   (64 * 1024) // Bytes of queued events per instance

struct inotify_event_hdr {
    int32_t wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len; // Of the name, NUL-padded to a multiple of 4
};

struct watch {
    struct watch *next;     // In the instance
    struct watch *next_all; // In `all_watches`
    struct inotify *in;
    struct vnode *vn;
    int wd;
    uint32_t mask;
};

struct inotify {
    struct vnode vn; // First, so that a vnode pointer is an instance pointer
    struct watch *watches;
    int next_wd;
    uint8_t *queue;
    size_t queued;
    bool overflowed;
};

static struct watch *all_watches;
static int watch_count; // Read without the lock to skip the work when nobody watches
static uint32_t next_cookie;

static size_t name_length(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static bool same_bytes(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static struct inotify *inotify_of(struct vnode *vn)
{
    return (struct inotify *)(void *)vn;
}

static void queue_event_locked(struct inotify *in, int wd, uint32_t mask, uint32_t cookie, const char *name)
{
    size_t name_len = name ? name_length(name) : 0;
    uint32_t padded = name_len ? (uint32_t)align_up(name_len + 1, 4) : 0;
    size_t size = sizeof(struct inotify_event_hdr) + padded;
    if (in->queued + size > IN_QUEUE_MAX) {
        if (!in->overflowed) {
            in->overflowed = true;
            queue_event_locked(in, -1, IN_Q_OVERFLOW, 0, NULL);
        }
        return;
    }
    if (!in->queue) {
        in->queue = (uint8_t *)kmalloc(IN_QUEUE_MAX + sizeof(struct inotify_event_hdr));
    }
    // Linux merges an event with an identical one at the end of the queue
    if (in->queued >= sizeof(struct inotify_event_hdr) && mask != IN_Q_OVERFLOW) {
        size_t at = 0;
        size_t last = 0;
        while (at < in->queued) {
            last = at;
            at += sizeof(struct inotify_event_hdr) + ((struct inotify_event_hdr *)(void *)(in->queue + at))->len;
        }
        struct inotify_event_hdr *h = (struct inotify_event_hdr *)(void *)(in->queue + last);
        const char *hname = (const char *)(h + 1);
        if (h->wd == wd && h->mask == mask && h->cookie == cookie && h->len == padded &&
            (padded == 0 || same_bytes(hname, name, name_len + 1))) {
            return;
        }
    }
    struct inotify_event_hdr h = {.wd = wd, .mask = mask, .cookie = cookie, .len = padded};
    memcpy(in->queue + in->queued, &h, sizeof(h));
    memset(in->queue + in->queued + sizeof(h), 0, padded);
    if (name_len) {
        memcpy(in->queue + in->queued + sizeof(h), name, name_len);
    }
    in->queued += size;
    sched_wakeup_io_locked(in);
}

// Unlink a watch from both lists and free it; the caller queues IN_IGNORED if it should.
static void drop_watch_locked(struct watch *w)
{
    for (struct watch **l = &w->in->watches; *l; l = &(*l)->next) {
        if (*l == w) {
            *l = w->next;
            break;
        }
    }
    for (struct watch **l = &all_watches; *l; l = &(*l)->next_all) {
        if (*l == w) {
            *l = w->next_all;
            break;
        }
    }
    __atomic_sub_fetch(&watch_count, 1, __ATOMIC_RELAXED);
    kfree(w);
}

void inotify_event(struct vnode *vn, uint32_t mask, uint32_t cookie, const char *name)
{
    if (__atomic_load_n(&watch_count, __ATOMIC_RELAXED) == 0 || !vn) {
        return;
    }
    spin_lock(&proc_lock);
    struct watch *next;
    for (struct watch *w = all_watches; w; w = next) {
        next = w->next_all;
        uint32_t want = mask & (IN_ALL_EVENTS | IN_ISDIR);
        if (w->vn != vn || !(w->mask & mask & IN_ALL_EVENTS)) {
            continue;
        }
        queue_event_locked(w->in, w->wd, want, cookie, name);
        if (w->mask & IN_ONESHOT) {
            queue_event_locked(w->in, w->wd, IN_IGNORED, 0, NULL);
            drop_watch_locked(w);
        }
    }
    spin_unlock(&proc_lock);
}

uint32_t inotify_cookie(void)
{
    return __atomic_add_fetch(&next_cookie, 1, __ATOMIC_RELAXED);
}

void inotify_vnode_gone(struct vnode *vn)
{
    if (__atomic_load_n(&watch_count, __ATOMIC_RELAXED) == 0) {
        return;
    }
    spin_lock(&proc_lock);
    struct watch *next;
    for (struct watch *w = all_watches; w; w = next) {
        next = w->next_all;
        if (w->vn == vn) {
            if (w->mask & IN_DELETE_SELF) {
                queue_event_locked(w->in, w->wd, IN_DELETE_SELF, 0, NULL);
            }
            queue_event_locked(w->in, w->wd, IN_IGNORED, 0, NULL);
            drop_watch_locked(w);
        }
    }
    spin_unlock(&proc_lock);
}

// ===== The descriptor =====

static ssize_t inotify_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct inotify *in = inotify_of(vn);
    spin_lock(&proc_lock);
    int err = 0;
    while (in->queued == 0 && err == 0) {
        err = (flags & O_NONBLOCK) ? -EAGAIN
              : sched_sleep_locked((uint64_t)(uintptr_t)in, 0, true) != 0 ? -ERESTARTSYS : 0;
    }
    size_t used = 0;
    while (err == 0 && used < in->queued) {
        const struct inotify_event_hdr *h = (const struct inotify_event_hdr *)(void *)(in->queue + used);
        size_t size = sizeof(*h) + h->len;
        if (used + size > len) {
            break;
        }
        used += size;
    }
    if (err == 0 && used == 0) {
        err = -EINVAL; // The buffer cannot hold the first event
    }
    if (err == 0) {
        memcpy(buf, in->queue, used);
        for (size_t i = used; i < in->queued; i++) { // Overlapping, toward the front
            in->queue[i - used] = in->queue[i];
        }
        in->queued -= used;
        in->overflowed = in->overflowed && in->queued > 0;
    }
    spin_unlock(&proc_lock);
    return err != 0 ? err : (ssize_t)used;
}

static short inotify_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    poll_register(inotify_of(vn));
    return (short)(events & (__atomic_load_n(&inotify_of(vn)->queued, __ATOMIC_ACQUIRE) ? POLLIN : 0));
}

static int inotify_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    if (req != FIONREAD) {
        return -ENOTTY;
    }
    int n = (int)__atomic_load_n(&inotify_of(vn)->queued, __ATOMIC_ACQUIRE);
    return copy_to_user(proc_current()->root_pt, arg_va, &n, sizeof(n)) ? 0 : -EFAULT;
}

static void inotify_release(struct vnode *vn)
{
    struct inotify *in = inotify_of(vn);
    spin_lock(&proc_lock);
    while (in->watches) {
        drop_watch_locked(in->watches);
    }
    spin_unlock(&proc_lock);
    kfree(in->queue);
    kfree(in);
}

static const struct vnode_ops inotify_ops = {
    .read = inotify_read, .poll = inotify_poll, .ioctl = inotify_ioctl, .release = inotify_release,
};

long inotify_init1(int flags)
{
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) {
        return -EINVAL;
    }
    static uint64_t next_ino = 1;
    struct inotify *in = (struct inotify *)kzalloc(sizeof(struct inotify));
    vnode_init(&in->vn, 0600);
    in->vn.type = VNODE_EVENT;
    in->vn.dev = DEV_EVENT;
    in->vn.ino = 0x100000 + __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    in->vn.nlink = 1;
    in->vn.ops = &inotify_ops;
    in->next_wd = 1;
    struct file *f = vfs_file_from_vnode(&in->vn, O_RDONLY | (flags & O_NONBLOCK));
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

// `target` is referenced by the caller, who drops it afterwards.
long inotify_add_watch(struct file *f, struct vnode *target, uint32_t mask)
{
    if (f->vnode->ops != &inotify_ops) {
        return -EINVAL;
    }
    if (!(mask & IN_ALL_EVENTS) || (mask & IN_MASK_ADD && mask & IN_MASK_CREATE)) {
        return -EINVAL;
    }
    if ((mask & IN_ONLYDIR) && target->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    struct inotify *in = inotify_of(f->vnode);
    long ret;
    spin_lock(&proc_lock);
    struct watch *w = in->watches;
    while (w && w->vn != target) {
        w = w->next;
    }
    uint32_t keep = mask & (IN_ALL_EVENTS | IN_ONESHOT | IN_EXCL_UNLINK);
    if (w) {
        if (mask & IN_MASK_CREATE) {
            ret = -EEXIST;
        } else {
            w->mask = (mask & IN_MASK_ADD) ? w->mask | keep : keep;
            ret = w->wd;
        }
    } else {
        w = (struct watch *)kzalloc(sizeof(struct watch));
        w->in = in;
        w->vn = target;
        w->wd = in->next_wd++;
        w->mask = keep;
        w->next = in->watches;
        in->watches = w;
        w->next_all = all_watches;
        all_watches = w;
        __atomic_add_fetch(&watch_count, 1, __ATOMIC_RELAXED);
        ret = w->wd;
    }
    spin_unlock(&proc_lock);
    return ret;
}

long inotify_rm_watch(struct file *f, int wd)
{
    if (f->vnode->ops != &inotify_ops) {
        return -EINVAL;
    }
    struct inotify *in = inotify_of(f->vnode);
    long ret = -EINVAL;
    spin_lock(&proc_lock);
    for (struct watch *w = in->watches; w; w = w->next) {
        if (w->wd == wd) {
            queue_event_locked(in, wd, IN_IGNORED, 0, NULL);
            drop_watch_locked(w);
            ret = 0;
            break;
        }
    }
    spin_unlock(&proc_lock);
    return ret;
}
