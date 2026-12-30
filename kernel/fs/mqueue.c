// FILE: kernel/fs/mqueue.c
// POSIX message queues: named queues of prioritized messages behind descriptors.
//
// Queues are kept by name in a list that holds a reference to each; descriptors hold more.
// mq_unlink() drops the name, and the queue goes when the last descriptor closes. State is
// protected by proc_lock, as for other event descriptors; message bodies are copied between
// user space and kernel buffers outside it.

#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "syscall.h"
#include "timer.h"
#include "vfs.h"

#define MQ_NAME_MAX  255
#define MQ_MAXMSG    10    // Defaults for queues created without attributes
#define MQ_MSGSIZE   8192
#define MQ_MAXMSG_LIMIT  256
#define MQ_MSGSIZE_LIMIT 65536
#define MQ_PRIO_MAX  32768
#define SI_MESGQ     (-3)
#define SIGEV_SIGNAL 0
#define SIGEV_NONE   1

struct mq_attr_user {
    int64_t flags, maxmsg, msgsize, curmsgs, pad[4];
};

struct mq_msg {
    struct mq_msg *next;
    unsigned prio;
    size_t len;
    uint8_t data[];
};

struct mqueue {
    struct vnode vn; // First, so that a vnode pointer is a queue pointer
    struct mqueue *next_named;
    char name[MQ_NAME_MAX + 1];
    struct mq_msg *msgs; // Highest priority first, then oldest first
    size_t count, maxmsg, msgsize, bytes;
    int notify_pid;      // Registered by mq_notify(), or 0
    int notify_how;
    int notify_sig;
    uint64_t notify_value;
    int receivers;       // Blocked in mq_timedreceive()
};

static struct mqueue *named; // Protected by proc_lock
static const struct vnode_ops mq_ops;

static struct mqueue *mq_of(struct vnode *vn)
{
    return (struct mqueue *)(void *)vn;
}

static bool same_name(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static struct mqueue *find_named_locked(const char *name)
{
    for (struct mqueue *q = named; q; q = q->next_named) {
        if (same_name(q->name, name)) {
            return q;
        }
    }
    return NULL;
}

static int check_name(const char *name)
{
    size_t n = 0;
    for (; name[n]; n++) {
        if (name[n] == '/') {
            return -EACCES;
        }
    }
    return n == 0 ? -ENOENT : n > MQ_NAME_MAX ? -ENAMETOOLONG : 0;
}

static int may_open(const struct mqueue *q, int flags)
{
    const struct proc_group *g = proc_current()->group;
    if (g->euid == 0) {
        return 0;
    }
    uint32_t bits = g->euid == q->vn.uid ? q->vn.mode >> 6 : g->egid == q->vn.gid ? q->vn.mode >> 3 : q->vn.mode;
    int acc = flags & O_ACCMODE;
    uint32_t want = acc == O_RDONLY ? 4 : acc == O_WRONLY ? 2 : 6;
    return (bits & want) == want ? 0 : -EACCES;
}

long mq_open_kernel(const char *name, int flags, uint32_t mode, vaddr_t attr_va)
{
    int err = check_name(name);
    if (err != 0) {
        return err;
    }
    if ((flags & O_ACCMODE) == O_ACCMODE) {
        return -EINVAL;
    }
    struct mq_attr_user attr = {.maxmsg = MQ_MAXMSG, .msgsize = MQ_MSGSIZE};
    if ((flags & O_CREAT) && attr_va &&
        !copy_from_user(proc_current()->root_pt, &attr, attr_va, sizeof(attr))) {
        return -EFAULT;
    }
    if ((flags & O_CREAT) && (attr.maxmsg <= 0 || attr.msgsize <= 0 || attr.maxmsg > MQ_MAXMSG_LIMIT ||
                              attr.msgsize > MQ_MSGSIZE_LIMIT)) {
        return -EINVAL;
    }
    struct mqueue *fresh = (struct mqueue *)kzalloc(sizeof(struct mqueue));
    struct proc_group *g = proc_current()->group;
    vnode_init(&fresh->vn, S_IFREG | ((mode & 0777) & ~g->umask));
    fresh->vn.type = VNODE_EVENT;
    fresh->vn.dev = DEV_EVENT;
    fresh->vn.nlink = 1;
    fresh->vn.uid = g->euid;
    fresh->vn.gid = g->egid;
    fresh->vn.ops = &mq_ops;
    static uint64_t next_ino = 1;
    fresh->vn.ino = 0x200000 + __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    for (size_t i = 0; name[i]; i++) {
        fresh->name[i] = name[i];
    }
    fresh->maxmsg = (size_t)attr.maxmsg;
    fresh->msgsize = (size_t)attr.msgsize;

    spin_lock(&proc_lock);
    struct mqueue *q = find_named_locked(name);
    if (q && (flags & O_CREAT) && (flags & O_EXCL)) {
        err = -EEXIST;
    } else if (!q && !(flags & O_CREAT)) {
        err = -ENOENT;
    } else if (q) {
        err = may_open(q, flags);
        if (err == 0) {
            vnode_get(&q->vn);
        }
    } else {
        q = fresh;
        fresh = NULL;
        q->next_named = named;
        named = q;
        vnode_get(&q->vn); // The name keeps the first reference; the descriptor gets this one
    }
    spin_unlock(&proc_lock);
    kfree(fresh);
    if (err != 0) {
        return err;
    }
    struct file *f = vfs_file_from_vnode(&q->vn, (flags & (O_ACCMODE | O_NONBLOCK)));
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

long mq_unlink_kernel(const char *name)
{
    int err = check_name(name);
    if (err != 0) {
        return err;
    }
    spin_lock(&proc_lock);
    struct mqueue *q = NULL;
    for (struct mqueue **l = &named; *l; l = &(*l)->next_named) {
        if (same_name((*l)->name, name)) {
            q = *l;
            const struct proc_group *g = proc_current()->group;
            if (g->euid != 0 && g->euid != q->vn.uid) {
                err = -EACCES;
                q = NULL;
            } else {
                *l = q->next_named;
            }
            break;
        }
    }
    spin_unlock(&proc_lock);
    if (!q) {
        return err ? err : -ENOENT;
    }
    vnode_put(&q->vn);
    return 0;
}

static struct mqueue *queue_of_fd(int fd, struct file **out)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f || f->vnode->ops != &mq_ops) {
        return NULL;
    }
    *out = f;
    return mq_of(f->vnode);
}

static int wait_locked(struct mqueue *q, uint64_t deadline)
{
    int err = sched_sleep_locked((uint64_t)(uintptr_t)q, deadline, true);
    return err == -ETIMEDOUT ? -ETIMEDOUT : err != 0 ? -EINTR : 0;
}

static int read_deadline(vaddr_t ts_va, uint64_t *deadline)
{
    *deadline = 0;
    if (!ts_va) {
        return 0;
    }
    uint64_t ns;
    int err = read_timespec(ts_va, &ns);
    if (err == 0) {
        *deadline = clock_deadline(0, ns); // CLOCK_REALTIME, absolute
        *deadline = *deadline ? *deadline : 1;
    }
    return err;
}

// A message arrived in an empty queue: notify the registered process once.
static void notify_locked(struct mqueue *q)
{
    if (!q->notify_pid || q->receivers > 0) {
        return;
    }
    struct process *p = proc_find_task_locked(q->notify_pid);
    if (p && q->notify_how == SIGEV_SIGNAL && q->notify_sig > 0) {
        struct ksiginfo info = {.code = SI_MESGQ, .pid = proc_current()->tgid,
                                .uid = proc_current()->group->uid, .value = q->notify_value};
        signal_send_group_locked(p->group, q->notify_sig, &info);
    }
    q->notify_pid = 0;
}

long mq_timedsend_kernel(int fd, vaddr_t buf_va, size_t len, unsigned prio, vaddr_t ts_va)
{
    struct file *f = NULL;
    struct mqueue *q = queue_of_fd(fd, &f);
    if (!q) {
        return -EBADF;
    }
    if ((f->flags & O_ACCMODE) == O_RDONLY) {
        return -EBADF;
    }
    if (prio >= MQ_PRIO_MAX) {
        return -EINVAL;
    }
    if (len > q->msgsize) {
        return -EMSGSIZE;
    }
    uint64_t deadline;
    int err = read_deadline(ts_va, &deadline);
    struct mq_msg *m = err == 0 ? (struct mq_msg *)kmalloc(sizeof(struct mq_msg) + len) : NULL;
    if (m) {
        m->prio = prio;
        m->len = len;
        m->next = NULL;
        if (len && !copy_from_user(proc_current()->root_pt, m->data, buf_va, len)) {
            err = -EFAULT;
        }
    }
    spin_lock(&proc_lock);
    while (err == 0 && q->count >= q->maxmsg) {
        err = (f->flags & O_NONBLOCK) ? -EAGAIN : wait_locked(q, deadline);
    }
    if (err == 0) {
        struct mq_msg **l = &q->msgs;
        while (*l && (*l)->prio >= prio) {
            l = &(*l)->next;
        }
        m->next = *l;
        *l = m;
        if (q->count++ == 0) {
            notify_locked(q);
        }
        q->bytes += len;
        sched_wakeup_io_locked(q);
        m = NULL;
    }
    spin_unlock(&proc_lock);
    kfree(m);
    return err == -EINTR ? -ERESTARTSYS : err;
}

long mq_timedreceive_kernel(int fd, vaddr_t buf_va, size_t len, vaddr_t prio_va, vaddr_t ts_va)
{
    struct file *f = NULL;
    struct mqueue *q = queue_of_fd(fd, &f);
    if (!q) {
        return -EBADF;
    }
    if ((f->flags & O_ACCMODE) == O_WRONLY) {
        return -EBADF;
    }
    if (len < q->msgsize) {
        return -EMSGSIZE;
    }
    uint64_t deadline;
    int err = read_deadline(ts_va, &deadline);
    struct mq_msg *m = NULL;
    spin_lock(&proc_lock);
    while (err == 0 && q->count == 0) {
        if (f->flags & O_NONBLOCK) {
            err = -EAGAIN;
            break;
        }
        q->receivers++;
        err = wait_locked(q, deadline);
        q->receivers--;
    }
    if (err == 0) {
        m = q->msgs;
        q->msgs = m->next;
        q->count--;
        q->bytes -= m->len;
        sched_wakeup_io_locked(q);
    }
    spin_unlock(&proc_lock);
    if (!m) {
        return err == -EINTR ? -ERESTARTSYS : err;
    }
    paddr_t pt = proc_current()->root_pt;
    unsigned prio = m->prio;
    bool ok = (m->len == 0 || copy_to_user(pt, buf_va, m->data, m->len)) &&
              (!prio_va || copy_to_user(pt, prio_va, &prio, sizeof(prio)));
    long n = (long)m->len;
    kfree(m);
    return ok ? n : -EFAULT;
}

long mq_notify_kernel(int fd, vaddr_t sev_va)
{
    struct file *f = NULL;
    struct mqueue *q = queue_of_fd(fd, &f);
    if (!q) {
        return -EBADF;
    }
    struct {
        uint64_t value;
        int32_t signo;
        int32_t notify;
    } sev = {0};
    if (sev_va && !copy_from_user(proc_current()->root_pt, &sev, sev_va, sizeof(sev))) {
        return -EFAULT;
    }
    if (sev_va && sev.notify != SIGEV_SIGNAL && sev.notify != SIGEV_NONE) {
        return -EINVAL; // SIGEV_THREAD needs netlink sockets, which vOS does not have
    }
    if (sev_va && sev.notify == SIGEV_SIGNAL && (sev.signo < 0 || sev.signo >= NSIG)) { // 0: no signal, as on Linux
        return -EINVAL;
    }
    int me = proc_current()->tgid;
    long err = 0;
    spin_lock(&proc_lock);
    if (q->notify_pid && !proc_find_task_locked(q->notify_pid)) {
        q->notify_pid = 0; // The process has gone
    }
    if (!sev_va) {
        if (q->notify_pid == me) {
            q->notify_pid = 0;
        }
    } else if (q->notify_pid) {
        err = -EBUSY;
    } else {
        q->notify_pid = me;
        q->notify_how = sev.notify;
        q->notify_sig = sev.signo;
        q->notify_value = sev.value;
    }
    spin_unlock(&proc_lock);
    return err;
}

long mq_getsetattr_kernel(int fd, vaddr_t new_va, vaddr_t old_va)
{
    struct file *f = NULL;
    struct mqueue *q = queue_of_fd(fd, &f);
    if (!q) {
        return -EBADF;
    }
    paddr_t pt = proc_current()->root_pt;
    struct mq_attr_user next;
    if (new_va && !copy_from_user(pt, &next, new_va, sizeof(next))) {
        return -EFAULT;
    }
    if (new_va && (next.flags & ~(int64_t)O_NONBLOCK)) {
        return -EINVAL;
    }
    struct mq_attr_user old = {0};
    spin_lock(&proc_lock);
    old.flags = f->flags & O_NONBLOCK;
    old.maxmsg = (int64_t)q->maxmsg;
    old.msgsize = (int64_t)q->msgsize;
    old.curmsgs = (int64_t)q->count;
    if (new_va) {
        f->flags = (f->flags & ~O_NONBLOCK) | (int)(next.flags & O_NONBLOCK);
    }
    spin_unlock(&proc_lock);
    return old_va && !copy_to_user(pt, old_va, &old, sizeof(old)) ? -EFAULT : 0;
}

// ===== The descriptor =====

static void put_num(char *buf, size_t *len, uint64_t v)
{
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) {
        buf[(*len)++] = tmp[--n];
    }
}

// read() gives a status line, as on Linux
static ssize_t mq_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
    struct mqueue *q = mq_of(vn);
    char text[128];
    size_t n = 0;
    const char *parts[] = {"QSIZE:", " NOTIFY:", " SIGNO:", " NOTIFY_PID:"};
    spin_lock(&proc_lock);
    uint64_t vals[] = {q->bytes, q->notify_pid ? (uint64_t)q->notify_how : 0,
                       q->notify_pid ? (uint64_t)q->notify_sig : 0, (uint64_t)q->notify_pid};
    spin_unlock(&proc_lock);
    for (int i = 0; i < 4; i++) {
        for (const char *c = parts[i]; *c; c++) {
            text[n++] = *c;
        }
        put_num(text, &n, vals[i]);
    }
    text[n++] = '\n';
    if (offset >= n) {
        return 0;
    }
    size_t give = n - offset < len ? n - offset : len;
    memcpy(buf, text + offset, give);
    return (ssize_t)give;
}

static short mq_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct mqueue *q = mq_of(vn);
    poll_register(q);
    size_t count = __atomic_load_n(&q->count, __ATOMIC_ACQUIRE);
    return (short)(events & ((count > 0 ? POLLIN : 0) | (count < q->maxmsg ? POLLOUT : 0)));
}

static void mq_release(struct vnode *vn)
{
    struct mqueue *q = mq_of(vn);
    while (q->msgs) {
        struct mq_msg *m = q->msgs;
        q->msgs = m->next;
        kfree(m);
    }
    kfree(q);
}

// Closing a descriptor of the queue removes the closing process's notification request.
static void mq_close(struct vnode *vn)
{
    struct mqueue *q = mq_of(vn);
    struct process *p = proc_current();
    spin_lock(&proc_lock);
    if (p && q->notify_pid == p->tgid) {
        q->notify_pid = 0;
    }
    spin_unlock(&proc_lock);
}

static const struct vnode_ops mq_ops = {.read = mq_read, .poll = mq_poll, .close = mq_close, .release = mq_release};
