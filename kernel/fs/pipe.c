// FILE: kernel/fs/pipe.c
// Anonymous pipes and named FIFOs

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "vfs.h"

// A pipe holds up to PIPE_MAX bytes, as on Linux: programs such as bash write a here-document
// of up to the capacity they measured on the build machine (64 KiB on Linux and macOS) into a
// pipe before they start its reader. The buffer starts at PIPE_MIN and doubles as data piles
// up, so an idle pipe costs 4 KiB of kernel memory, not 64.
#define PIPE_MAX        65536U
#define PIPE_MIN        4096U
#define PIPE_BUF_ATOMIC 4096U // POSIX PIPE_BUF: writes up to this size are atomic

struct pipe_buf {
    struct spinlock lock;
    int users;    // Open ends plus opens in progress; protected by pipe_attach_lock
    int readers;
    int writers;
    uint32_t reader_opens; // Total opens, so that a waiting opener sees even a brief peer
    uint32_t writer_opens;
    size_t read_pos;
    size_t count;
    size_t cap; // Size of data, a power of two from PIPE_MIN to PIPE_MAX
    uint8_t *data;
};

static struct spinlock pipe_attach_lock = SPINLOCK_INIT("pipe_attach");
static uint64_t next_pipe_ino = 1;

static bool can_read(int flags)
{
    return (flags & O_ACCMODE) != O_WRONLY;
}

static bool can_write(int flags)
{
    return (flags & O_ACCMODE) != O_RDONLY;
}

static void attach(struct vnode *vn)
{
    struct pipe_buf *fresh = (struct pipe_buf *)kzalloc(sizeof(struct pipe_buf));
    spin_init(&fresh->lock, "pipe");
    fresh->cap = PIPE_MIN;
    fresh->data = (uint8_t *)kmalloc(PIPE_MIN);
    spin_lock(&pipe_attach_lock);
    if (!vn->pipe) {
        vn->pipe = fresh;
        fresh = NULL;
    }
    vn->pipe->users++;
    spin_unlock(&pipe_attach_lock);
    if (fresh) {
        kfree(fresh->data);
        kfree(fresh);
    }
}

static void detach(struct vnode *vn)
{
    spin_lock(&pipe_attach_lock);
    struct pipe_buf *pb = vn->pipe;
    bool last = --pb->users == 0;
    if (last) {
        vn->pipe = NULL;
    }
    spin_unlock(&pipe_attach_lock);
    if (last) {
        kfree(pb->data);
        kfree(pb);
    }
}

static void add_ends(struct pipe_buf *pb, int flags)
{
    if (can_read(flags)) {
        pb->readers++;
        pb->reader_opens++;
    }
    if (can_write(flags)) {
        pb->writers++;
        pb->writer_opens++;
    }
    proc_wakeup_io(pb);
}

static void drop_ends(struct pipe_buf *pb, int flags)
{
    pb->readers -= can_read(flags);
    pb->writers -= can_write(flags);
    proc_wakeup_io(pb);
}

int vfs_pipe(struct file **out_r, struct file **out_w)
{
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    vnode_init(vn, S_IFIFO | 0600);
    vn->dev = DEV_PIPE;
    vn->ino = __atomic_fetch_add(&next_pipe_ino, 1, __ATOMIC_RELAXED);
    vn->nlink = 1;
    vn->ops = &pipe_ops;
    attach(vn);
    attach(vn);
    add_ends(vn->pipe, O_RDWR);
    *out_r = vfs_file_from_vnode(vn, O_RDONLY);
    *out_w = vfs_file_from_vnode(vnode_get(vn), O_WRONLY);
    return 0;
}

int pipe_open_fifo(struct vnode *vn, int flags)
{
    attach(vn);
    struct pipe_buf *pb = vn->pipe;
    int err = 0;
    spin_lock(&pb->lock);
    if ((flags & O_ACCMODE) == O_WRONLY && (flags & O_NONBLOCK) && pb->readers == 0) {
        err = -ENXIO;
    } else {
        add_ends(pb, flags);
        // Opening one side waits for the other, unless O_NONBLOCK or O_RDWR.
        bool reader = (flags & O_ACCMODE) == O_RDONLY;
        const int *peers = reader ? &pb->writers : &pb->readers;
        const uint32_t *opens = reader ? &pb->writer_opens : &pb->reader_opens;
        uint32_t seen = *opens;
        while (!(flags & O_NONBLOCK) && (flags & O_ACCMODE) != O_RDWR && *peers == 0 && *opens == seen) {
            if (proc_sleep(pb, &pb->lock, 0, true) != 0) {
                drop_ends(pb, flags);
                err = -ERESTARTSYS;
                break;
            }
        }
    }
    spin_unlock(&pb->lock);
    if (err != 0) {
        detach(vn);
    }
    return err;
}

void pipe_close_end(struct vnode *vn, int flags)
{
    struct pipe_buf *pb = vn->pipe;
    spin_lock(&pb->lock);
    drop_ends(pb, flags);
    spin_unlock(&pb->lock);
    detach(vn);
}

ssize_t pipe_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct pipe_buf *pb = vn->pipe;
    spin_lock(&pb->lock);
    while (pb->count == 0) {
        ssize_t ret = pb->writers == 0 ? 0
                    : (flags & O_NONBLOCK) ? -EAGAIN
                    : proc_sleep(pb, &pb->lock, 0, true) != 0 ? -ERESTARTSYS : 1;
        if (ret <= 0) {
            spin_unlock(&pb->lock);
            return ret;
        }
    }
    size_t n = len < pb->count ? len : pb->count;
    size_t first = pb->cap - pb->read_pos < n ? pb->cap - pb->read_pos : n;
    memcpy(buf, pb->data + pb->read_pos, first);
    memcpy((uint8_t *)buf + first, pb->data, n - first);
    pb->read_pos = (pb->read_pos + n) & (pb->cap - 1);
    pb->count -= n;
    proc_wakeup_io(pb);
    spin_unlock(&pb->lock);
    return (ssize_t)n;
}

// Grow the buffer so that it can take want more bytes, up to PIPE_MAX. Called and returns with
// pb->lock held, but drops it to allocate.
static void grow(struct pipe_buf *pb, size_t want)
{
    size_t cap = pb->cap;
    while (cap < PIPE_MAX && cap - pb->count < want) {
        cap *= 2;
    }
    if (cap == pb->cap) {
        return;
    }
    spin_unlock(&pb->lock);
    uint8_t *fresh = (uint8_t *)kmalloc(cap);
    spin_lock(&pb->lock);
    if (cap <= pb->cap) { // Another writer grew it meanwhile
        spin_unlock(&pb->lock);
        kfree(fresh);
        spin_lock(&pb->lock);
        return;
    }
    size_t first = pb->cap - pb->read_pos < pb->count ? pb->cap - pb->read_pos : pb->count;
    memcpy(fresh, pb->data + pb->read_pos, first);
    memcpy(fresh + first, pb->data, pb->count - first);
    uint8_t *old = pb->data;
    pb->data = fresh;
    pb->cap = cap;
    pb->read_pos = 0;
    spin_unlock(&pb->lock);
    kfree(old);
    spin_lock(&pb->lock);
}

ssize_t pipe_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)offset;
    struct pipe_buf *pb = vn->pipe;
    size_t need = len <= PIPE_BUF_ATOMIC ? len : 1;
    size_t written = 0;
    ssize_t err = 0;
    spin_lock(&pb->lock);
    while (written < len) {
        if (pb->readers == 0) {
            err = -EPIPE;
            break;
        }
        if (pb->cap - pb->count < len - written && pb->cap < PIPE_MAX) {
            grow(pb, len - written);
            continue; // The lock was dropped: look at the pipe again
        }
        size_t space = pb->cap - pb->count;
        if (space < need) {
            if (flags & O_NONBLOCK) {
                err = -EAGAIN;
                break;
            }
            if (written > 0) {
                proc_wakeup_io(pb);
            }
            if (proc_sleep(pb, &pb->lock, 0, true) != 0) {
                err = -ERESTARTSYS;
                break;
            }
            continue;
        }
        size_t n = len - written < space ? len - written : space;
        size_t pos = (pb->read_pos + pb->count) & (pb->cap - 1);
        size_t first = pb->cap - pos < n ? pb->cap - pos : n;
        memcpy(pb->data + pos, (const uint8_t *)buf + written, first);
        memcpy(pb->data, (const uint8_t *)buf + written + first, n - first);
        pb->count += n;
        written += n;
    }
    if (written > 0) {
        proc_wakeup_io(pb);
    }
    spin_unlock(&pb->lock);
    return written > 0 ? (ssize_t)written : err;
}

short pipe_poll(struct vnode *vn, int flags, short events)
{
    struct pipe_buf *pb = vn->pipe;
    short revents = 0;
    poll_register(pb);
    spin_lock(&pb->lock);
    if (can_read(flags)) {
        if (pb->count > 0) {
            revents |= (short)(events & POLLIN);
        }
        // A FIFO that no writer has opened yet is idle, not hung up.
        if (pb->writers == 0 && pb->writer_opens > 0) {
            revents |= POLLHUP;
        }
    }
    if (can_write(flags)) {
        if (pb->readers == 0) {
            revents |= POLLERR;
        } else if (pb->count < PIPE_MAX) {
            revents |= (short)(events & POLLOUT);
        }
    }
    spin_unlock(&pb->lock);
    return revents;
}

static void pipe_release(struct vnode *vn)
{
    kfree(vn);
}

const struct vnode_ops pipe_ops = {.release = pipe_release};
