// FILE: kernel/drivers/pty.c
// Pseudo-terminals: /dev/ptmx creates a pair, and its slave appears as /dev/pts/N

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "tty.h"

#define PTY_MAX      256
#define PTY_RESERVE  32 // The last free pairs are only for root, so one user can't take them all
#define TTY_GID      5

static struct tty *ptys[PTY_MAX]; // Protected by the terminal list lock

struct tty *pty_find_session(int sid)
{
    for (int i = 0; i < PTY_MAX; i++) {
        if (ptys[i] && ptys[i]->session == sid) {
            return ptys[i];
        }
    }
    return NULL;
}

void pty_unlist(struct tty *t)
{
    ptys[t->index] = NULL;
}

// ===== Master =====

static struct tty *pty_of(const struct vnode *vn)
{
    return (struct tty *)vn->priv;
}

// All slaves are closed. A master whose slave was never open waits for it instead.
static bool slave_gone(const struct tty *t)
{
    return t->opened && t->slaves == 0;
}

static ssize_t ptm_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct tty *t = pty_of(vn);
    int err = 0;
    spin_lock(&t->lock);
    while (t->out_count == 0 && err == 0) {
        err = slave_gone(t) ? -EIO
            : flags & O_NONBLOCK ? -EAGAIN
            : proc_sleep(&t->out, &t->lock, 0, true);
    }
    size_t n = len < t->out_count ? len : t->out_count;
    if (n > 0) {
        size_t first = TTY_OUT_SIZE - t->out_head;
        if (first > n) {
            first = n;
        }
        memcpy(buf, t->out + t->out_head, first);
        if (n > first) {
            memcpy((uint8_t *)buf + first, t->out, n - first);
        }
        t->out_head = (t->out_head + n) % TTY_OUT_SIZE;
        t->out_count -= n;
        proc_wakeup_io(&t->out_count);
    }
    spin_unlock(&t->lock);
    return n > 0 ? (ssize_t)n : err == -EINTR ? -ERESTARTSYS : err;
}

static ssize_t ptm_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)offset;
    struct tty *t = pty_of(vn);
    size_t n = 0;
    int err = 0;
    spin_lock(&t->lock);
    while (n < len) {
        if (tty_has_room(t)) {
            tty_input(t, ((const uint8_t *)buf)[n++]);
            continue;
        }
        if (n > 0) {
            proc_wakeup_io(&t->in_queue);
        }
        err = slave_gone(t) ? -EIO
            : flags & O_NONBLOCK ? -EAGAIN
            : proc_sleep(&t->in_count, &t->lock, 0, true);
        if (err != 0) {
            break;
        }
    }
    if (n > 0) {
        proc_wakeup_io(&t->in_queue);
    }
    if (t->out_count > 0) {
        proc_wakeup_io(&t->out); // Echo
    }
    spin_unlock(&t->lock);
    return n > 0 ? (ssize_t)n : err == -EINTR ? -ERESTARTSYS : err;
}

static short ptm_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct tty *t = pty_of(vn);
    short revents = 0;
    tty_poll_register(t);
    spin_lock(&t->lock);
    if (t->out_count > 0) {
        revents |= (short)(events & POLLIN);
    }
    if (tty_has_room(t)) {
        revents |= (short)(events & POLLOUT);
    }
    if (slave_gone(t)) {
        revents |= POLLHUP;
    }
    spin_unlock(&t->lock);
    return revents;
}

static int ptm_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    struct tty *t = pty_of(vn);
    paddr_t root_pt = proc_current()->root_pt;
    int32_t value = req == TIOCGPTN ? t->index : t->locked;
    switch (req) {
    case TIOCGPTN:
    case TIOCGPTLCK:
        return copy_to_user(root_pt, arg_va, &value, sizeof(value)) ? 0 : -EFAULT;
    case TIOCSPTLCK:
        if (!copy_from_user(root_pt, &value, arg_va, sizeof(value))) {
            return -EFAULT;
        }
        t->locked = value != 0;
        return 0;
    default:
        return tty_do_ioctl(t, true, req, arg_va);
    }
}

// pts_lookup() hands out the slave's node without a reference: the path walk takes one later,
// still under the namespace lock. tty_hangup() takes the pair off the list, so no new lookup finds
// it, and the barrier waits for walks that found it before, so the reference they take is counted
// before the master's own is dropped. Without it the last reference could go twice and free the
// terminal twice.
static void ptm_release(struct vnode *vn)
{
    struct tty *t = pty_of(vn);
    tty_hangup(t);
    vfs_lookup_barrier();
    vnode_put_locked(&t->node);
    kfree(vn);
}

static const struct vnode_ops ptm_ops = {
    .read = ptm_read,
    .write = ptm_write,
    .poll = ptm_poll,
    .ioctl = ptm_ioctl,
    .release = ptm_release,
};

// Every open of /dev/ptmx creates a new pair and returns its master.
static int ptmx_open(struct vnode **vn, int flags)
{
    (void)flags;
    const struct proc_group *g = proc_current()->group;
    struct tty *t = (struct tty *)kzalloc(sizeof(struct tty));
    t->is_pty = true;
    t->locked = true;
    t->index = -1;

    pty_list_lock();
    int free_pairs = 0;
    for (int i = 0; i < PTY_MAX; i++) {
        free_pairs += ptys[i] == NULL;
    }
    bool may_take = free_pairs > PTY_RESERVE || (g && g->euid == 0);
    for (int i = 0; may_take && i < PTY_MAX && t->index < 0; i++) {
        if (!ptys[i]) {
            t->index = i;
            tty_setup(t, &tty_ops, 0620, 136UL << 8 | (uint64_t)i);
            t->node.dev = DEV_PTS;
            t->node.ino = (uint64_t)i + 3;
            t->node.uid = g ? g->euid : 0;
            t->node.gid = TTY_GID;
            ptys[i] = t;
        }
    }
    pty_list_unlock();
    if (t->index < 0) {
        kfree(t);
        return -ENOSPC;
    }

    struct vnode *master = (struct vnode *)kzalloc(sizeof(struct vnode));
    vnode_init(master, (*vn)->mode);
    master->dev = DEV_PTS;
    master->ino = 2;
    master->rdev = (*vn)->rdev;
    master->nlink = 1;
    master->ops = &ptm_ops;
    master->priv = t;
    vnode_put(*vn);
    *vn = master;
    return 0;
}

const struct vnode_ops ptmx_ops = {.open = ptmx_open};

// ===== /dev/pts =====

static struct vnode *pts_lookup(struct vnode *dir, const char *name)
{
    (void)dir;
    int index = 0;
    const char *p = name;
    while (*p >= '0' && *p <= '9' && index < PTY_MAX) {
        index = index * 10 + (*p++ - '0');
    }
    if (*p || p == name || (name[0] == '0' && name[1]) || index >= PTY_MAX) {
        return NULL;
    }
    pty_list_lock();
    struct vnode *vn = ptys[index] ? &ptys[index]->node : NULL;
    pty_list_unlock();
    return vn;
}

static ssize_t pts_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    (void)dir;
    size_t used = 0;
    for (; *offset < PTY_MAX; (*offset)++) {
        size_t i = *offset;
        pty_list_lock();
        bool exists = ptys[i] != NULL;
        pty_list_unlock();
        char name[3] = {(char)('0' + i / 100), (char)('0' + i / 10 % 10), (char)('0' + i % 10)};
        size_t skip = i < 10 ? 2 : i < 100 ? 1 : 0;
        if (exists && !vfs_emit_dirent(buf, len, &used, i + 3, (int64_t)i + 1, S_IFCHR, name + skip, 3 - skip)) {
            break;
        }
    }
    return (ssize_t)used;
}

const struct vnode_ops pts_dir_ops = {.lookup = pts_lookup, .getdents64 = pts_getdents64};
