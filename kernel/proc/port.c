// FILE: kernel/proc/port.c
// Ports: vOS's native message queues, whose rights are file descriptors (docs/ports.md)

#include "cap.h"
#include "kernel.h"
#include "mm.h"
#include "port.h"
#include "proc.h"
#include "proc_internal.h"
#include "qos.h"
#include "syscall.h"
#include "trap.h"
#include "vfs.h"

// A queued message. Its files, reply right, and pages are references it owns; they are dropped
// with no port lock held, since dropping a right may take the lock of the port it names.
struct kmsg {
    struct kmsg *next;
    uint32_t id;
    uint32_t flags; // PORT_MSG_* as delivered
    uint32_t size;
    int nfiles;
    struct file **files;
    struct file *reply; // A send-once right
    paddr_t *pages;
    size_t npages;
    int32_t pid, uid, gid;
    uint8_t qos; // The sender's effective QoS class, which a request lends its receiver
    struct port_post *post; // A post's own message: never freed by the queue
    uint8_t data[];
};

// A message that kernel code (a driver's interrupt) posts again and again: preallocated, so that
// posting needs no memory, and queued at most once, with what happened since folded into it
struct port_post {
    struct port *port;
    struct kmsg *msg;
    bool queued; // Under port->lock
};

struct port {
    struct spinlock lock;
    int refs;    // Rights that name it, its file-system name, and a pending port_call()
    bool dead;   // The receive right is gone
    int senders; // Send and send-once rights that exist, plus the name
    int count;
    struct kmsg *head, *tail;
    struct vnode *name;      // Published node, referenced; protected by names_lock
    struct port *next_named; // names list
    // The thread that last took a message (under lock), and the QoS class that queued requests
    // lend it until a receiver takes the next message (under proc_lock)
    struct process *last_rx;
    int last_rx_tid;
    struct process *lend_to;
    int lend_tid;
    uint8_t lend_qos;
};

enum right_kind { RIGHT_RECEIVE, RIGHT_SEND, RIGHT_ONCE };

struct right {
    struct vnode vn; // First, so that the vnode is the right
    enum right_kind kind;
    struct port *port;
    bool spent; // Send-once: used
    // Send-once: the thread that received the request this right answers, which runs at least at
    // the requester's QoS class until the right is used or closed. Under proc_lock.
    struct process *boosted;
    int boosted_tid;
    uint8_t boost_qos;
};

// For /proc/vos/ports
static uint64_t stat_calls, stat_handoffs, stat_boosts, stat_lends;

static struct spinlock names_lock = SPINLOCK_INIT("port_names");
static struct port *named;

static const struct vnode_ops receive_ops, send_ops;

// Receivers wait on a channel of their own, so that a send wakes a receiver and not a sender
// waiting for room (which waits on the port itself, as pollers do)
static const void *recv_chan(const struct port *port)
{
    return &port->head;
}

// Something a receiver waits for happened: a message, the last sender gone, the port destroyed.
// With `handoff`, the sender is about to give up its hart (it waits for the answer, or it has
// just answered), so a waiting receiver is handed it directly (sched_handoff_locked).
// Returns whether a receiver was waiting.
static bool wake_receivers(struct port *port, bool handoff)
{
    bool woke = false;
    spin_lock(&proc_lock);
    if (handoff) {
        int h = sched_handoff_locked((uint64_t)(uintptr_t)recv_chan(port));
        woke = h != 0;
        if (h == 2) {
            __atomic_add_fetch(&stat_handoffs, 1, __ATOMIC_RELAXED);
        }
    } else {
        woke = sched_wakeup_locked((uint64_t)(uintptr_t)recv_chan(port)) > 0;
    }
    sched_wakeup_io_locked(port);
    spin_unlock(&proc_lock);
    return woke;
}

// The request a send-once right answers lends the receiving thread its QoS class, until the
// right is used or closed
static void boost(struct right *once, int qos)
{
    if (qos <= QOS_UNSPECIFIED) {
        return;
    }
    struct process *p = proc_current();
    spin_lock(&proc_lock);
    if (once->boost_qos == 0) {
        once->boosted = p;
        once->boosted_tid = p->pid;
        once->boost_qos = (uint8_t)qos;
        sched_qos_override_add_locked(p, qos);
        __atomic_add_fetch(&stat_boosts, 1, __ATOMIC_RELAXED);
    }
    spin_unlock(&proc_lock);
}

static void unboost(struct right *once)
{
    spin_lock(&proc_lock);
    if (once->boost_qos != 0) {
        // Unless the thread has exited (its overrides went with it) and its slot was reused
        struct process *p = proc_find_task_locked(once->boosted_tid);
        if (p == once->boosted) {
            sched_qos_override_remove_locked(p, once->boost_qos);
        }
        once->boost_qos = 0;
        once->boosted = NULL;
    }
    spin_unlock(&proc_lock);
}

// ===== Objects =====

// The loan of queued requests ends (proc_lock held)
static void unlend_locked(struct port *port)
{
    if (port->lend_qos != 0) {
        struct process *t = proc_find_task_locked(port->lend_tid);
        if (t == port->lend_to) {
            sched_qos_override_remove_locked(t, port->lend_qos);
        }
        port->lend_qos = 0;
        port->lend_to = NULL;
    }
}

// A request waits in the queue: the thread that took the last message, which will most likely
// take this one when it is done with what it is doing, runs at least at the request's class
// until a receiver takes the next message (port->lock held)
static void lend(struct port *port, int qos)
{
    if (qos <= QOS_UNSPECIFIED || qos <= port->lend_qos || !port->last_rx) {
        return;
    }
    spin_lock(&proc_lock);
    struct process *t = proc_find_task_locked(port->last_rx_tid);
    if (t == port->last_rx) {
        unlend_locked(port);
        sched_qos_override_add_locked(t, qos);
        port->lend_to = t;
        port->lend_tid = t->pid;
        port->lend_qos = (uint8_t)qos;
        __atomic_add_fetch(&stat_lends, 1, __ATOMIC_RELAXED);
    }
    spin_unlock(&proc_lock);
}

static void unlend(struct port *port)
{
    if (__atomic_load_n(&port->lend_qos, __ATOMIC_RELAXED) == 0) {
        return;
    }
    spin_lock(&proc_lock);
    unlend_locked(port);
    spin_unlock(&proc_lock);
}

static void kmsg_free(struct kmsg *m)
{
    for (int i = 0; i < m->nfiles; i++) {
        vfs_close(m->files[i]);
    }
    kfree(m->files);
    vfs_close(m->reply);
    for (size_t i = 0; i < m->npages; i++) {
        free_page(m->pages[i]);
    }
    kfree(m->pages);
    kfree(m);
}

static void kmsg_free_list(struct kmsg *m)
{
    while (m) {
        struct kmsg *next = m->next;
        kmsg_free(m);
        m = next;
    }
}

static struct port *port_new(void)
{
    struct port *port = (struct port *)kzalloc(sizeof(*port));
    spin_init(&port->lock, "port");
    port->refs = 1;
    return port;
}

static void port_put(struct port *port)
{
    if (__atomic_sub_fetch(&port->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        kfree(port);
    }
}

static void unname(struct port *port)
{
    struct vnode *node = NULL;
    spin_lock(&names_lock);
    for (struct port **pp = &named; *pp; pp = &(*pp)->next_named) {
        if (*pp == port) {
            *pp = port->next_named;
            node = port->name;
            port->name = NULL;
            break;
        }
    }
    spin_unlock(&names_lock);
    if (node) {
        vnode_put(node);
        port_put(port);
    }
}

// The receive right's end: the port is destroyed and what it held is dropped.
static void port_destroy(struct port *port)
{
    unname(port);
    spin_lock(&port->lock);
    port->dead = true;
    struct kmsg *queued = NULL;
    for (struct kmsg *m = port->head, *next; m; m = next) {
        next = m->next;
        if (m->post) {
            m->post->queued = false; // Its owner frees it
        } else {
            m->next = queued;
            queued = m;
        }
    }
    port->head = port->tail = NULL;
    port->count = 0;
    unlend(port);
    wake_receivers(port, false);
    spin_unlock(&port->lock);
    kmsg_free_list(queued);
    port_put(port);
}

// A right to `port`, holding a reference that the caller passes to it
static struct right *right_new(struct port *port, enum right_kind kind)
{
    struct right *r = (struct right *)kzalloc(sizeof(*r));
    vnode_init(&r->vn, 0600);
    r->vn.type = VNODE_EVENT;
    r->vn.dev = DEV_EVENT;
    static uint64_t next_ino = 1;
    r->vn.ino = __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    r->vn.nlink = 1;
    r->vn.ops = kind == RIGHT_RECEIVE ? &receive_ops : &send_ops;
    r->kind = kind;
    r->port = port;
    if (kind != RIGHT_RECEIVE) {
        spin_lock(&port->lock);
        port->senders++;
        spin_unlock(&port->lock);
    }
    return r;
}

static void right_release(struct vnode *vn)
{
    struct right *r = (struct right *)(void *)vn;
    if (r->kind == RIGHT_RECEIVE) {
        port_destroy(r->port);
    } else {
        if (r->kind == RIGHT_ONCE) {
            unboost(r);
        }
        spin_lock(&r->port->lock);
        r->port->senders--;
        wake_receivers(r->port, false); // The receiver may now see no senders
        spin_unlock(&r->port->lock);
        port_put(r->port);
    }
    kfree(r);
}

static short receive_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct port *port = ((struct right *)(void *)vn)->port;
    short revents = 0;
    poll_register(port);
    spin_lock(&port->lock);
    if (port->count > 0) {
        revents |= (short)(events & POLLIN);
    } else if (port->senders == 0) {
        revents |= POLLHUP;
    }
    spin_unlock(&port->lock);
    return revents;
}

static short send_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct right *r = (struct right *)(void *)vn;
    struct port *port = r->port;
    short revents = 0;
    poll_register(port);
    spin_lock(&port->lock);
    if (port->dead || __atomic_load_n(&r->spent, __ATOMIC_RELAXED)) {
        revents |= POLLERR | POLLHUP;
    } else if (port->count < PORT_QUEUE_MAX) {
        revents |= (short)(events & POLLOUT);
    }
    spin_unlock(&port->lock);
    return revents;
}

static const struct vnode_ops receive_ops = {.poll = receive_poll, .release = right_release};
static const struct vnode_ops send_ops = {.poll = send_poll, .release = right_release};

static struct right *right_of(struct file *f)
{
    return f && (f->vnode->ops == &receive_ops || f->vnode->ops == &send_ops) ? (struct right *)(void *)f->vnode
                                                                               : NULL;
}

bool port_is_receive_right(const struct file *f)
{
    return f && f->vnode->ops == &receive_ops;
}

static long install(struct right *r, int flags)
{
    struct file *f = vfs_file_from_vnode(&r->vn, O_RDWR | ((flags & PORT_NONBLOCK) ? O_NONBLOCK : 0));
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & PORT_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

// The right behind descriptor `fd` of the kinds in `kinds` (a bit per kind) with Capsicum `need`
static struct right *get_right(int fd, unsigned kinds, uint64_t need, struct file **out)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    struct right *r = right_of(f);
    if (!r || !(kinds & (1u << r->kind)) || (__atomic_load_n(&f->rights, __ATOMIC_ACQUIRE) & need) != need) {
        return NULL;
    }
    if (out) {
        *out = f;
    }
    return r;
}

static uint64_t deadline_of(uint64_t timeout_ns)
{
    return timeout_ns == 0 ? 0 : monotonic_ns() + timeout_ns;
}

static bool from_user(void *dst, vaddr_t va, size_t len)
{
    return len == 0 || copy_from_user(proc_current()->root_pt, dst, va, len);
}

static bool to_user(vaddr_t va, const void *src, size_t len)
{
    return len == 0 || copy_to_user(proc_current()->root_pt, va, src, len);
}

// ===== Sending =====

static void stamp(struct kmsg *m)
{
    struct process *p = proc_current();
    m->pid = p->tgid;
    m->uid = (int32_t)p->group->euid;
    m->gid = (int32_t)p->group->egid;
    m->qos = (uint8_t)sched_qos_effective(p);
}

// Build a message from a user's port_msg. `reply_va` of a port_call() is not read here.
static int build(const struct port_msg *um, struct kmsg **out)
{
    if (um->size > PORT_INLINE_MAX || um->nfds > PORT_FDS_MAX || um->region_len > PORT_REGION_MAX ||
        um->region_len % PAGE_SIZE != 0 || (um->flags & ~(uint32_t)PORT_MSG_MOVE)) {
        return -EINVAL;
    }
    struct kmsg *m = (struct kmsg *)kzalloc(sizeof(*m) + um->size);
    m->id = um->id;
    m->size = um->size;
    int err = from_user(m->data, um->data, um->size) ? 0 : -EFAULT;
    int32_t fds[PORT_FDS_MAX];
    if (err == 0 && um->nfds > 0) {
        err = from_user(fds, um->fds, um->nfds * sizeof(int32_t)) ? 0 : -EFAULT;
    }
    if (err == 0 && um->nfds > 0) {
        m->files = (struct file **)kmalloc(um->nfds * sizeof(*m->files));
    }
    for (uint32_t i = 0; err == 0 && i < um->nfds; i++) {
        struct file *f = proc_fd_ref(fds[i]);
        if (!f) {
            err = -EBADF;
        } else if (port_is_receive_right(f)) {
            vfs_close(f);
            err = -EINVAL; // Receive rights move only by fork and exec
        } else {
            m->files[m->nfiles++] = f;
        }
    }
    if (err == 0 && um->region_len > 0) {
        m->npages = um->region_len / PAGE_SIZE;
        m->pages = (paddr_t *)kmalloc(m->npages * sizeof(paddr_t));
        err = mm_take_pages(proc_current()->group->mm, um->region, um->region_len, m->pages, false);
        if (err != 0) {
            m->npages = 0;
        } else {
            m->flags |= PORT_MSG_HAS_REGION;
        }
    }
    stamp(m);
    if (err != 0) {
        kmsg_free(m);
        return err;
    }
    *out = m;
    return 0;
}

// Queue `m` on the port of `r`, waiting for room. On failure the caller still owns `m`. An answer
// (through a send-once right) and the request of a port_call() hand a waiting receiver the hart.
static int enqueue(struct right *r, struct kmsg *m, int flags, uint64_t deadline, bool call)
{
    struct port *port = r->port;
    int err = 0;
    spin_lock(&port->lock);
    while (!port->dead && port->count >= PORT_QUEUE_MAX && err == 0) {
        if (flags & PORT_NONBLOCK) {
            err = -EAGAIN;
        } else {
            int e = proc_sleep(port, &port->lock, deadline, true);
            err = e == -ETIMEDOUT ? -ETIMEDOUT : e != 0 ? -EINTR : 0;
        }
    }
    if (err == 0 && port->dead) {
        err = -EPIPE;
    }
    if (err == 0 && r->kind == RIGHT_ONCE && __atomic_exchange_n(&r->spent, true, __ATOMIC_ACQ_REL)) {
        err = -EBADF;
    }
    if (err == 0) {
        m->next = NULL;
        if (port->tail) {
            port->tail->next = m;
        } else {
            port->head = m;
        }
        port->tail = m;
        port->count++;
        if (r->kind == RIGHT_ONCE) {
            unboost(r); // Answered: the receiver goes back to its own class
        }
        uint8_t qos = m->qos;
        bool request = m->reply != NULL;
        // With no receiver waiting, the request waits for one that is busy
        if (!wake_receivers(port, call || r->kind == RIGHT_ONCE) && request) {
            lend(port, qos);
        }
    }
    spin_unlock(&port->lock);
    return err;
}

static int file_flags(struct file *f)
{
    return (__atomic_load_n(&f->flags, __ATOMIC_RELAXED) & O_NONBLOCK) ? PORT_NONBLOCK : 0;
}

// Attach the reply right of descriptor `reply` (moved on success)
static int take_reply(int reply, struct kmsg *m)
{
    if (reply < 0) {
        return 0;
    }
    struct file *f = proc_fd_ref(reply);
    struct right *r = right_of(f);
    if (!r || r->kind != RIGHT_ONCE) {
        vfs_close(f);
        return -EBADF;
    }
    m->reply = f;
    return 0;
}

static long port_send(int fd, vaddr_t msg_va, int flags, uint64_t timeout_ns)
{
    struct file *f = NULL;
    struct right *r = get_right(fd, 1u << RIGHT_SEND | 1u << RIGHT_ONCE, CAP_WRITE, &f);
    if (!r) {
        return -EBADF;
    }
    struct port_msg um;
    if (!from_user(&um, msg_va, sizeof(um))) {
        return -EFAULT;
    }
    struct kmsg *m = NULL;
    int err = build(&um, &m);
    if (err == 0 && (err = take_reply(um.reply, m)) == 0) {
        err = enqueue(r, m, flags | file_flags(f), deadline_of(timeout_ns), false);
    }
    if (err != 0) {
        if (m) {
            kmsg_free(m);
        }
        return err;
    }
    if (um.reply >= 0) {
        proc_fd_close(proc_current(), um.reply);
    }
    if (um.region_len > 0 && (um.flags & PORT_MSG_MOVE)) {
        mm_munmap(proc_current()->group->mm, um.region, um.region_len);
    }
    if (r->kind == RIGHT_ONCE) {
        proc_fd_close(proc_current(), fd); // Spent
    }
    return 0;
}

static long port_send_short(int fd, uint32_t id, int flags, const uint64_t w[4])
{
    struct file *f = NULL;
    struct right *r = get_right(fd, 1u << RIGHT_SEND | 1u << RIGHT_ONCE, CAP_WRITE, &f);
    if (!r) {
        return -EBADF;
    }
    if (id > 0x7fffffffU) {
        return -EINVAL;
    }
    struct kmsg *m = (struct kmsg *)kzalloc(sizeof(*m) + PORT_SHORT_SIZE);
    m->id = id;
    m->flags = PORT_MSG_SHORT;
    m->size = PORT_SHORT_SIZE;
    memcpy(m->data, w, PORT_SHORT_SIZE);
    stamp(m);
    int err = enqueue(r, m, flags | file_flags(f), 0, false);
    if (err != 0) {
        kmsg_free(m);
        return err;
    }
    if (r->kind == RIGHT_ONCE) {
        proc_fd_close(proc_current(), fd);
    }
    return 0;
}

// ===== Receiving =====

// Take the first message of `port` if it fits; otherwise -EMSGSIZE with what it needs.
static int dequeue(struct port *port, const struct port_msg *um, bool want_short, int flags, uint64_t deadline,
                   struct kmsg **out, uint32_t need[2])
{
    int err = 0;
    struct kmsg *spare = NULL; // For a copy of a post's message, which stays with its owner
    spin_lock(&port->lock);
    for (;;) {
        struct kmsg *m = port->head;
        if (m) {
            if (want_short ? !(m->flags & PORT_MSG_SHORT) : m->size > um->capacity || (uint32_t)m->nfiles > um->fd_capacity) {
                need[0] = m->size;
                need[1] = (uint32_t)m->nfiles;
                err = -EMSGSIZE;
                break;
            }
            if (m->post && !spare) {
                spin_unlock(&port->lock);
                spare = (struct kmsg *)kzalloc(sizeof(*spare) + PORT_SHORT_SIZE);
                spin_lock(&port->lock);
                continue; // The queue may have changed meanwhile
            }
            port->head = m->next;
            if (!port->head) {
                port->tail = NULL;
            }
            port->count--;
            port->last_rx = proc_current();
            port->last_rx_tid = port->last_rx->pid;
            unlend(port); // The receiver serves this one at its own class (deliver())
            proc_wakeup_io(port); // Room for a waiting sender
            if (m->post) {
                struct kmsg *copy = spare;
                spare = NULL;
                copy->id = m->id;
                copy->flags = m->flags;
                copy->size = m->size;
                memcpy(copy->data, m->data, m->size);
                memset(m->data, 0, m->size);
                m->post->queued = false;
                m = copy;
            }
            *out = m;
            break;
        }
        if (port->senders == 0) {
            err = -EPIPE;
            break;
        }
        if (flags & PORT_NONBLOCK) {
            err = -EAGAIN;
            break;
        }
        int e = proc_sleep(recv_chan(port), &port->lock, deadline, true);
        if (e != 0) {
            err = e == -ETIMEDOUT ? -ETIMEDOUT : deadline != 0 ? -EINTR : -ERESTARTSYS;
            break;
        }
    }
    spin_unlock(&port->lock);
    kfree(spare);
    return err;
}

// Hand `m` to the current process, filling `um`; `m` is consumed.
static int deliver(struct kmsg *m, struct port_msg *um, vaddr_t msg_va, int flags)
{
    struct process *p = proc_current();
    uint8_t fd_flags = (flags & PORT_RECV_CLOEXEC) ? FD_CLOEXEC : 0;
    if (m->reply) {
        boost(right_of(m->reply), m->qos); // A request: serve it at the requester's class
    }
    int err = to_user(um->data, m->data, m->size) ? 0 : -EFAULT;
    int32_t fds[PORT_FDS_MAX];
    int installed = 0;
    for (; err == 0 && installed < m->nfiles; installed++) {
        int fd = proc_fd_alloc_flags(p, m->files[installed], fd_flags);
        if (fd < 0) {
            err = fd;
            break;
        }
        m->files[installed] = NULL; // Now the descriptor's
        fds[installed] = fd;
    }
    if (err == 0 && installed > 0 && !to_user(um->fds, fds, (size_t)installed * sizeof(int32_t))) {
        err = -EFAULT;
    }
    int reply = -1;
    if (err == 0 && m->reply) {
        reply = proc_fd_alloc_flags(p, m->reply, fd_flags);
        if (reply < 0) {
            err = reply;
        } else {
            m->reply = NULL;
        }
    }
    vaddr_t region = 0;
    size_t region_len = m->npages * PAGE_SIZE;
    if (err == 0 && m->npages > 0) {
        err = mm_give_pages(p->group->mm, m->pages, m->npages, &region);
        m->npages = 0; // Mapped, or dropped
    }
    if (err == 0) {
        um->id = m->id;
        um->flags = m->flags;
        um->size = m->size;
        um->nfds = (uint32_t)m->nfiles;
        um->reply = reply;
        um->region = region;
        um->region_len = region_len;
        um->pid = m->pid;
        um->uid = m->uid;
        um->gid = m->gid;
        if (msg_va && !to_user(msg_va, um, sizeof(*um))) {
            err = -EFAULT;
        }
    }
    if (err != 0) {
        // Undo what was handed over: the message is lost either way.
        for (int i = 0; i < installed; i++) {
            proc_fd_close(p, fds[i]);
        }
        if (reply >= 0) {
            proc_fd_close(p, reply);
        }
        if (region) {
            mm_munmap(p->group->mm, region, region_len);
        }
    }
    for (int i = 0; i < m->nfiles; i++) {
        if (m->files[i]) {
            vfs_close(m->files[i]);
        }
    }
    m->nfiles = 0;
    kmsg_free(m);
    return err;
}

static long port_recv(int fd, vaddr_t msg_va, int flags, uint64_t timeout_ns)
{
    struct file *f = NULL;
    struct right *r = get_right(fd, 1u << RIGHT_RECEIVE, CAP_READ, &f);
    if (!r) {
        return -EBADF;
    }
    struct port_msg um;
    if (!from_user(&um, msg_va, sizeof(um))) {
        return -EFAULT;
    }
    struct kmsg *m = NULL;
    uint32_t need[2];
    int err = dequeue(r->port, &um, false, flags | file_flags(f), deadline_of(timeout_ns), &m, need);
    if (err == -EMSGSIZE) {
        um.size = need[0];
        um.nfds = need[1];
        return to_user(msg_va, &um, sizeof(um)) ? -EMSGSIZE : -EFAULT;
    }
    return err != 0 ? err : deliver(m, &um, msg_va, flags);
}

static long port_recv_short(int fd, int flags, uint64_t w[4])
{
    struct file *f = NULL;
    struct right *r = get_right(fd, 1u << RIGHT_RECEIVE, CAP_READ, &f);
    if (!r) {
        return -EBADF;
    }
    struct kmsg *m = NULL;
    uint32_t need[2];
    struct port_msg none = {0};
    int err = dequeue(r->port, &none, true, flags | file_flags(f), 0, &m, need);
    if (err != 0) {
        return err;
    }
    memcpy(w, m->data, PORT_SHORT_SIZE);
    long id = m->id;
    kmsg_free(m);
    return id;
}

// ===== Calls =====

static long port_call(int fd, vaddr_t req_va, vaddr_t reply_va, uint64_t timeout_ns)
{
    struct file *f = NULL;
    struct right *r = get_right(fd, 1u << RIGHT_SEND, CAP_WRITE, &f);
    if (!r) {
        return -EBADF;
    }
    struct port_msg req, reply;
    if (!from_user(&req, req_va, sizeof(req)) || !from_user(&reply, reply_va, sizeof(reply))) {
        return -EFAULT;
    }
    if (req.reply >= 0) {
        return -EINVAL;
    }
    uint64_t deadline = deadline_of(timeout_ns);
    struct kmsg *m = NULL;
    int err = build(&req, &m);
    if (err != 0) {
        return err;
    }
    // The answer comes back on a port of its own, which only this call receives from.
    struct port *rp = port_new();
    __atomic_add_fetch(&rp->refs, 1, __ATOMIC_RELAXED); // For the send-once right
    struct right *once = right_new(rp, RIGHT_ONCE);
    m->reply = vfs_file_from_vnode(&once->vn, O_RDWR);
    __atomic_add_fetch(&stat_calls, 1, __ATOMIC_RELAXED);
    err = enqueue(r, m, file_flags(f), deadline, true);
    if (err != 0) {
        kmsg_free(m); // Drops the send-once right
        port_destroy(rp);
        return err;
    }
    if (req.region_len > 0 && (req.flags & PORT_MSG_MOVE)) {
        mm_munmap(proc_current()->group->mm, req.region, req.region_len);
    }
    struct kmsg *answer = NULL;
    uint32_t need[2];
    err = dequeue(rp, &reply, false, 0, deadline, &answer, need);
    if (err == -ERESTARTSYS) {
        err = -EINTR; // Restarting would send the request again
    }
    if (err == -EMSGSIZE) {
        // Too large for the buffer: the answer is dropped, and its size is reported.
        spin_lock(&rp->lock);
        answer = rp->head;
        rp->head = rp->tail = NULL;
        rp->count = 0;
        spin_unlock(&rp->lock);
        kmsg_free_list(answer);
        answer = NULL;
        reply.size = need[0];
        reply.nfds = need[1];
        if (!to_user(reply_va, &reply, sizeof(reply))) {
            err = -EFAULT;
        }
    }
    if (err == 0) {
        err = deliver(answer, &reply, reply_va, 0);
    }
    port_destroy(rp);
    return err;
}

// ===== Names =====

static int path_from_user(vaddr_t va, char path[VFS_PATH_MAX])
{
    ssize_t n = copy_strn_from_user(proc_current()->root_pt, path, va, VFS_PATH_MAX);
    return n < 0 ? -EFAULT : n >= VFS_PATH_MAX ? -ENAMETOOLONG : n == 0 ? -ENOENT : 0;
}

static long port_publish(int fd, vaddr_t path_va, uint32_t mode)
{
    struct right *r = get_right(fd, 1u << RIGHT_RECEIVE | 1u << RIGHT_SEND, 0, NULL);
    if (!r) {
        return -EBADF;
    }
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    int err = path_from_user(path_va, path);
    struct vnode *node = NULL;
    if (err == 0) {
        err = vfs_mksock(path, &node);
    }
    kfree(path);
    if (err != 0) {
        return err == -EEXIST ? -EADDRINUSE : err;
    }
    struct vattr va = {.set_mode = true, .mode = S_IFSOCK | (mode & 07777 & ~proc_current()->group->umask)};
    vfs_setattr(node, &va, false);
    struct port *port = r->port;
    spin_lock(&names_lock);
    if (port->name || __atomic_load_n(&port->dead, __ATOMIC_ACQUIRE)) {
        err = -EEXIST;
    } else {
        port->name = node;
        port->next_named = named;
        named = port;
        __atomic_add_fetch(&port->refs, 1, __ATOMIC_RELAXED);
        spin_lock(&port->lock);
        port->senders++;
        spin_unlock(&port->lock);
        node = NULL;
    }
    spin_unlock(&names_lock);
    vnode_put(node);
    return err;
}

static long port_lookup(vaddr_t path_va, int flags)
{
    if (flags & ~(PORT_CLOEXEC | PORT_NONBLOCK)) {
        return -EINVAL;
    }
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    int err = path_from_user(path_va, path);
    struct vnode *node = NULL;
    if (err == 0) {
        err = vfs_lookupat(NULL, path, true, &node);
    }
    kfree(path);
    if (err == 0) {
        err = vfs_access(node, W_OK, true);
    }
    if (err != 0) {
        vnode_put(node);
        return err;
    }
    struct port *port = NULL;
    spin_lock(&names_lock);
    for (struct port *q = named; q; q = q->next_named) {
        if (q->name == node) {
            port = q;
            __atomic_add_fetch(&port->refs, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    spin_unlock(&names_lock);
    vnode_put(node);
    if (!port) {
        return -ECONNREFUSED;
    }
    return install(right_new(port, RIGHT_SEND), flags);
}

// ===== System calls =====

// ===== Posts =====

struct port_post *port_post_new(int fd, uint32_t id, int *err)
{
    struct right *r = get_right(fd, 1u << RIGHT_SEND, CAP_WRITE, NULL);
    if (!r) {
        *err = -EBADF;
        return NULL;
    }
    if (id > 0x7fffffffU) {
        *err = -EINVAL;
        return NULL;
    }
    struct port_post *pp = (struct port_post *)kzalloc(sizeof(*pp));
    struct kmsg *m = (struct kmsg *)kzalloc(sizeof(*m) + PORT_SHORT_SIZE);
    m->id = id;
    m->flags = PORT_MSG_SHORT;
    m->size = PORT_SHORT_SIZE;
    m->post = pp;
    pp->msg = m;
    pp->port = r->port;
    __atomic_add_fetch(&r->port->refs, 1, __ATOMIC_ACQ_REL);
    spin_lock(&r->port->lock);
    r->port->senders++; // A sender for as long as the post exists
    spin_unlock(&r->port->lock);
    return pp;
}

void port_post_fire(struct port_post *pp, uint64_t bits)
{
    struct port *port = pp->port;
    spin_lock(&port->lock);
    uint64_t w[4];
    memcpy(w, pp->msg->data, sizeof(w));
    w[0] |= bits;
    w[1]++;
    memcpy(pp->msg->data, w, sizeof(w));
    if (!port->dead && !pp->queued) {
        struct kmsg *m = pp->msg;
        m->next = NULL;
        if (port->tail) {
            port->tail->next = m;
        } else {
            port->head = m;
        }
        port->tail = m;
        port->count++;
        pp->queued = true;
        wake_receivers(port, false);
    }
    spin_unlock(&port->lock);
}

void port_post_free(struct port_post *pp)
{
    if (!pp) {
        return;
    }
    struct port *port = pp->port;
    spin_lock(&port->lock);
    if (pp->queued) {
        struct kmsg *prev = NULL;
        for (struct kmsg *m = port->head; m; prev = m, m = m->next) {
            if (m == pp->msg) {
                if (prev) {
                    prev->next = m->next;
                } else {
                    port->head = m->next;
                }
                if (port->tail == m) {
                    port->tail = prev;
                }
                port->count--;
                break;
            }
        }
        pp->queued = false;
    }
    port->senders--;
    wake_receivers(port, false);
    spin_unlock(&port->lock);
    kfree(pp->msg);
    kfree(pp);
    port_put(port);
}

long sys_port(long nr, const uint64_t a[6], struct trap_frame *frame)
{
    switch (nr) {
    case SYS_port_create: {
        int flags = (int)a[0];
        if (flags & ~(PORT_CLOEXEC | PORT_NONBLOCK)) {
            return -EINVAL;
        }
        return install(right_new(port_new(), RIGHT_RECEIVE), flags);
    }
    case SYS_port_send_right: {
        int flags = (int)a[1];
        if (flags & ~(PORT_CLOEXEC | PORT_NONBLOCK)) {
            return -EINVAL;
        }
        struct right *r = get_right((int)a[0], 1u << RIGHT_RECEIVE, 0, NULL);
        if (!r) {
            return -EBADF;
        }
        __atomic_add_fetch(&r->port->refs, 1, __ATOMIC_RELAXED);
        return install(right_new(r->port, RIGHT_SEND), flags);
    }
    case SYS_port_send:
        return port_send((int)a[0], (vaddr_t)a[1], (int)a[2] & PORT_NONBLOCK, a[3]);
    case SYS_port_recv:
        return port_recv((int)a[0], (vaddr_t)a[1], (int)a[2] & (PORT_NONBLOCK | PORT_RECV_CLOEXEC), a[3]);
    case SYS_port_call:
        return port_call((int)a[0], (vaddr_t)a[1], (vaddr_t)a[2], a[3]);
    case SYS_port_send_short: {
        // Every argument register carries a word, so the flags travel in the upper half of the
        // id: without them a send to a full queue would have no way to give up (docs/ports.md).
        uint64_t w[4] = {a[2], a[3], a[4], a[5]};
        int flags = (int)(a[1] >> 32) & PORT_NONBLOCK;
        if ((a[1] >> 32) & ~(uint64_t)PORT_NONBLOCK) {
            return -EINVAL;
        }
        return port_send_short((int)a[0], (uint32_t)a[1], flags, w);
    }
    case SYS_port_recv_short: {
        uint64_t w[4];
        long id = port_recv_short((int)a[0], (int)a[1] & PORT_NONBLOCK, w);
        if (id >= 0) {
            for (int i = 0; i < 4; i++) {
                arch_syscall_set_arg(frame, i + 1, w[i]);
            }
        }
        return id;
    }
    case SYS_port_publish:
        return port_publish((int)a[0], (vaddr_t)a[1], (uint32_t)a[2]);
    case SYS_port_lookup:
        return port_lookup((vaddr_t)a[0], (int)a[1]);
    default:
        return -ENOSYS;
    }
}

static void put_stat(char *buf, size_t cap, size_t *len, const char *name, uint64_t v)
{
    char digits[21];
    int n = 0;
    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    for (const char *c = name; *c && *len + 1 < cap; c++) {
        buf[(*len)++] = *c;
    }
    while (n > 0 && *len + 1 < cap) {
        buf[(*len)++] = digits[--n];
    }
    if (*len + 1 < cap) {
        buf[(*len)++] = '\n';
    }
}

// Calls made, requests whose receiver was handed the caller's hart (and answers handed back),
// and requests that lent their receiver a QoS class
size_t port_proc_status(char *buf, size_t cap)
{
    size_t len = 0;
    put_stat(buf, cap, &len, "calls ", __atomic_load_n(&stat_calls, __ATOMIC_RELAXED));
    put_stat(buf, cap, &len, "handoffs ", __atomic_load_n(&stat_handoffs, __ATOMIC_RELAXED));
    put_stat(buf, cap, &len, "boosts ", __atomic_load_n(&stat_boosts, __ATOMIC_RELAXED));
    put_stat(buf, cap, &len, "lends ", __atomic_load_n(&stat_lends, __ATOMIC_RELAXED));
    return len;
}
