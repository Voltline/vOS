// FILE: kernel/net/unix.c
// Unix domain sockets
//
// A send appends a message to the queue of the receiving socket. Stream sockets ignore the
// message boundaries when reading, except where credentials or descriptors are attached. One lock
// protects all sockets; threads that wait for a socket's queue to change sleep on the socket.

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "socket.h"
#include "syscall.h"
#include "vfs.h"

#define BACKLOG_MAX    128
#define PATH_OFFSET    offsetof(struct sockaddr_un, sun_path)
#define MIN_FREE_PAGES 1024 // Leave the rest of the memory to the kernel
#define FILES_COST     (253 * sizeof(struct file *)) // socket.c allocates room for SCM_MAX_FD
#define ACCT_SLOTS     64

struct unix_msg {
    struct unix_msg *next;
    struct socket_addr from;
    struct ucred cred;
    struct file **files;
    int nfiles;
    size_t cost;          // Memory charged for it while it is queued
    uint32_t charged_uid; // Who sent it, for the limits on queued memory and descriptors
    int charged_files;    // Its descriptors counted against that user
    size_t len;
    size_t pos; // Stream data before this offset has been read
    uint8_t data[];
};

struct unix_sock {
    struct socket base;
    int refs;      // One from the vnode or accept queue, one from each socket with this `peer`
    bool closed;
    bool listening;
    bool binding;  // bind() has succeeded or is in progress
    int shut;      // SHUT_RCV | SHUT_SND
    struct unix_sock *peer; // Stays set after the peer has closed
    struct socket_addr addr;
    struct vnode *node; // File system node of a path address
    struct unix_sock *next_bound;

    struct unix_msg *head, *tail;
    size_t queued; // Memory used by the messages, for flow control
    long inflight; // References from queued messages to files of this socket

    struct unix_sock *pending; // Connections waiting for accept(), oldest first
    struct unix_sock *next_pending;
    int npending;
    int backlog;

    struct vnode *vn; // While a file refers to the socket
    struct unix_sock *next_all, **prev_all;
    // Scratch space of the garbage collector
    struct unix_sock *gc_owner; // Listener of a connection not accepted yet, else the socket
    long gc_queued;             // References from queued messages to files of this socket
    long gc_file_refs;          // All references to those files
    int gc_files;               // Distinct files among them
    bool gc_candidate, gc_reachable;
    size_t gc_first, gc_count;   // Range of the references from its queues in the sorted array
    struct unix_sock *gc_next;   // Work list
};

static struct spinlock unix_lock = SPINLOCK_INIT("unix");
static struct unix_sock *bound = NULL;

static struct unix_sock *all_socks = NULL;

// Messages with descriptors that nobody will receive. Closing a descriptor can release another
// socket with such messages, so they are closed in a loop instead of recursively.
static struct unix_msg *garbage = NULL;
static bool collecting = false;
static bool gc_running = false;
static long queued_files = 0; // Descriptors in queues, to skip collections when there are none

// What each user has queued. Every socket queue is bounded by its sender's SO_SNDBUF, but the
// number of sockets is not, so without these a user could fill the kernel's memory with queued
// messages, and keep any number of descriptors alive in queues. Root is not limited per user;
// everyone shares the total.
struct unix_acct {
    bool used;
    uint32_t uid;
    size_t bytes;
    long files;
};
static struct unix_acct accts[ACCT_SLOTS];
static size_t total_bytes = 0;

static struct unix_sock *sock_of(const struct file *f);

static struct unix_sock *to_unix(struct socket *s)
{
    return (struct unix_sock *)s;
}

static bool is_connected_type(const struct unix_sock *s)
{
    return s->base.type != SOCK_DGRAM;
}

static struct ucred current_cred(bool effective)
{
    const struct proc_group *g = proc_current()->group;
    return (struct ucred){.pid = g->tgid, .uid = effective ? g->euid : g->uid, .gid = effective ? g->egid : g->gid};
}

static void put_sock_locked(struct unix_sock *s)
{
    if (--s->refs == 0) {
        *s->prev_all = s->next_all;
        if (s->next_all) {
            s->next_all->prev_all = s->prev_all;
        }
        kfree(s);
    }
}

static void set_peer_locked(struct unix_sock *s, struct unix_sock *peer)
{
    struct unix_sock *old = s->peer;
    if (peer) {
        peer->refs++;
    }
    s->peer = peer;
    if (old) {
        put_sock_locked(old);
    }
}

// ===== Message queues =====

static size_t msg_cost(const struct unix_msg *msg)
{
    return msg->cost;
}

static size_t total_limit(void)
{
    return pmm_total_pages() * PAGE_SIZE / 4;
}

static size_t user_limit(void)
{
    return pmm_total_pages() * PAGE_SIZE / 16;
}

static struct unix_acct *acct_locked(uint32_t uid, bool create)
{
    struct unix_acct *free_slot = NULL;
    for (int i = 0; i < ACCT_SLOTS; i++) {
        if (accts[i].used && accts[i].uid == uid) {
            return &accts[i];
        }
        if (!accts[i].used && !free_slot) {
            free_slot = &accts[i];
        }
    }
    if (create && free_slot) {
        *free_slot = (struct unix_acct){.used = true, .uid = uid};
        return free_slot;
    }
    return NULL;
}

static void acct_trim_locked(struct unix_acct *a)
{
    if (a && a->bytes == 0 && a->files == 0) {
        a->used = false;
    }
}

// Charge a message to its sender before it is queued; fails if a limit would be passed.
static int charge_locked(struct unix_msg *msg, int nfiles)
{
    const struct proc_group *g = proc_current()->group;
    bool privileged = g->euid == 0;
    msg->cost = sizeof(*msg) + msg->len + (nfiles > 0 ? FILES_COST : 0);
    if (total_bytes + msg->cost > total_limit()) {
        return -ENOBUFS;
    }
    struct unix_acct *a = acct_locked(g->uid, true);
    if (!a) {
        return -ENOBUFS;
    }
    if (!privileged && a->bytes + msg->cost > user_limit()) {
        acct_trim_locked(a);
        return -ENOBUFS;
    }
    if (!privileged && nfiles > 0 && a->files + nfiles > (long)g->nofile_cur) {
        acct_trim_locked(a);
        return -ETOOMANYREFS;
    }
    a->bytes += msg->cost;
    a->files += nfiles;
    total_bytes += msg->cost;
    msg->charged_uid = g->uid;
    msg->charged_files = nfiles;
    return 0;
}

// A message has left its queue: its memory no longer counts.
static void uncharge_bytes_locked(struct unix_msg *msg)
{
    struct unix_acct *a = acct_locked(msg->charged_uid, false);
    if (a) {
        a->bytes -= msg->cost;
        acct_trim_locked(a);
    }
    total_bytes -= msg->cost;
}

// Its descriptors have left it, received or about to be closed.
static void uncharge_files_locked(struct unix_msg *msg)
{
    for (int i = 0; i < msg->nfiles; i++) {
        struct unix_sock *t = sock_of(msg->files[i]);
        if (t) {
            t->inflight--;
        }
    }
    struct unix_acct *a = acct_locked(msg->charged_uid, false);
    if (a) {
        a->files -= msg->charged_files;
        acct_trim_locked(a);
    }
    msg->charged_files = 0;
}

static void uncharge_list_locked(struct unix_msg *msg)
{
    for (; msg; msg = msg->next) {
        uncharge_bytes_locked(msg);
    }
}

static void push_locked(struct unix_sock *s, struct unix_msg *msg)
{
    if (s->tail) {
        s->tail->next = msg;
    } else {
        s->head = msg;
    }
    s->tail = msg;
    s->queued += msg_cost(msg);
    queued_files += msg->nfiles;
    for (int i = 0; i < msg->nfiles; i++) {
        struct unix_sock *t = sock_of(msg->files[i]);
        if (t) {
            t->inflight++;
        }
    }
    proc_wakeup_io(s);
}

static struct unix_msg *pop_locked(struct unix_sock *s)
{
    struct unix_msg *msg = s->head;
    s->head = msg->next;
    if (!s->head) {
        s->tail = NULL;
    }
    s->queued -= msg_cost(msg);
    uncharge_bytes_locked(msg);
    msg->next = NULL;
    proc_wakeup_io(s);
    return msg;
}

// Free messages that were removed from their queue.
static void discard(struct unix_msg *msg)
{
    while (msg) {
        struct unix_msg *next = msg->next;
        if (msg->nfiles == 0) {
            kfree(msg);
        } else {
            spin_lock(&unix_lock);
            queued_files -= msg->nfiles;
            uncharge_files_locked(msg);
            msg->next = garbage;
            garbage = msg;
            spin_unlock(&unix_lock);
        }
        msg = next;
    }

    spin_lock(&unix_lock);
    if (!collecting) {
        collecting = true;
        while (garbage) {
            msg = garbage;
            garbage = msg->next;
            spin_unlock(&unix_lock);
            for (int i = 0; i < msg->nfiles; i++) {
                vfs_close(msg->files[i]);
            }
            kfree(msg->files);
            kfree(msg);
            spin_lock(&unix_lock);
        }
        collecting = false;
    }
    spin_unlock(&unix_lock);
}

// A sender may exceed the limit with its last message, so any message fits into an empty queue.
static bool has_room(const struct unix_sock *from, const struct unix_sock *to)
{
    return to->queued < (size_t)from->base.sndbuf;
}

// ===== Addresses =====

static bool same_addr(const struct socket_addr *a, const struct socket_addr *b)
{
    for (uint32_t i = 0; i < a->len; i++) {
        if (a->raw[i] != b->raw[i]) {
            return false;
        }
    }
    return a->len == b->len;
}

// Find the socket bound to a file system node or, if `node` is NULL, to an abstract address.
static struct unix_sock *find_bound_locked(const struct vnode *node, const struct socket_addr *addr)
{
    struct unix_sock *s = bound;
    while (s && !(s->node == node && (node || same_addr(&s->addr, addr)))) {
        s = s->next_bound;
    }
    return s;
}

static bool is_abstract(const struct socket_addr *addr)
{
    return addr->un.sun_path[0] == '\0';
}

static int check_addr(const struct socket_addr *addr)
{
    return addr->family == AF_UNIX && addr->len > PATH_OFFSET && addr->len <= sizeof(addr->un) ? 0 : -EINVAL;
}

// The path of an address, which need not be terminated. get_addr() has cleared what follows it.
static const char *addr_path(const struct socket_addr *addr)
{
    return addr->un.sun_path;
}

// Resolve a destination. A path yields its node with a reference, an abstract address NULL.
static int resolve(const struct socket_addr *addr, struct vnode **node)
{
    *node = NULL;
    int err = check_addr(addr);
    if (err != 0 || is_abstract(addr)) {
        return err;
    }
    err = vfs_lookupat(NULL, addr_path(addr), true, node);
    if (err != 0) {
        return err;
    }
    err = vfs_access(*node, W_OK, true);
    if (err == 0 && (*node)->type != VNODE_SOCKET) {
        err = -ECONNREFUSED;
    }
    if (err != 0) {
        vnode_put(*node);
        *node = NULL;
    }
    return err;
}

static int find_target_locked(const struct unix_sock *s, const struct vnode *node,
                              const struct socket_addr *addr, struct unix_sock **out)
{
    *out = find_bound_locked(node, addr);
    return !*out ? -ECONNREFUSED : (*out)->base.type != s->base.type ? -EPROTOTYPE : 0;
}

static void add_bound_locked(struct unix_sock *s)
{
    s->next_bound = bound;
    bound = s;
}

// Bind to an unused abstract address of five hexadecimal digits.
static void autobind_locked(struct unix_sock *s)
{
    static uint32_t next = 0;
    s->addr.family = AF_UNIX;
    s->addr.len = PATH_OFFSET + 6;
    do {
        for (int i = 0; i < 5; i++) {
            s->addr.un.sun_path[1 + i] = "0123456789abcdef"[(next >> (16 - 4 * i)) & 15];
        }
        next++;
    } while (find_bound_locked(NULL, &s->addr));
    add_bound_locked(s);
}

static int unix_bind(struct socket *so, const struct socket_addr *addr)
{
    struct unix_sock *s = to_unix(so);
    bool any = addr->family == AF_UNIX && addr->len == PATH_OFFSET;
    int err = any ? 0 : check_addr(addr);
    if (err != 0) {
        return err;
    }
    spin_lock(&unix_lock);
    if (s->binding) {
        err = -EINVAL;
    } else if (any) {
        autobind_locked(s);
    } else if (is_abstract(addr)) {
        err = find_bound_locked(NULL, addr) ? -EADDRINUSE : 0;
        if (err == 0) {
            s->addr = *addr;
            add_bound_locked(s);
        }
    }
    s->binding = s->binding || err == 0;
    spin_unlock(&unix_lock);
    if (err != 0 || any || is_abstract(addr)) {
        return err;
    }

    struct vnode *node = NULL;
    err = vfs_mksock(addr_path(addr), &node);
    spin_lock(&unix_lock);
    if (err == 0) {
        s->node = node;
        s->addr = *addr;
        s->addr.len = PATH_OFFSET + 1;
        for (const char *p = addr_path(addr); *p; p++) {
            s->addr.len++;
        }
        add_bound_locked(s);
    } else {
        s->binding = false;
    }
    spin_unlock(&unix_lock);
    return err == -EEXIST ? -EADDRINUSE : err;
}

static int unix_getname(struct socket *so, struct socket_addr *addr, bool peer)
{
    spin_lock(&unix_lock);
    const struct unix_sock *s = peer ? to_unix(so)->peer : to_unix(so);
    if (s) {
        *addr = s->addr;
        if (addr->len == 0) {
            addr->family = AF_UNIX;
            addr->len = PATH_OFFSET;
        }
    }
    spin_unlock(&unix_lock);
    return s ? 0 : -ENOTCONN;
}

// ===== Creating and closing =====

static const struct socket_ops unix_ops;
static const struct vnode_ops unix_vnode_ops;

static struct unix_sock *new_sock(int type)
{
    struct unix_sock *s = (struct unix_sock *)kzalloc(sizeof(*s));
    socket_init(&s->base, &unix_ops, AF_UNIX, type, 0);
    s->refs = 1;
    spin_lock(&unix_lock);
    s->next_all = all_socks;
    s->prev_all = &all_socks;
    if (all_socks) {
        all_socks->prev_all = &s->next_all;
    }
    all_socks = s;
    spin_unlock(&unix_lock);
    return s;
}

static struct vnode *new_vnode(struct unix_sock *s)
{
    struct vnode *vn = socket_vnode(&s->base, &unix_vnode_ops);
    spin_lock(&unix_lock);
    s->vn = vn;
    spin_unlock(&unix_lock);
    return vn;
}

static int check_type(int type, int protocol)
{
    if (protocol != 0 && protocol != AF_UNIX) {
        return -EPROTONOSUPPORT;
    }
    return type == SOCK_STREAM || type == SOCK_DGRAM || type == SOCK_SEQPACKET ? 0 : -ESOCKTNOSUPPORT;
}

int unix_socket_create(int type, int protocol, struct vnode **out)
{
    int err = check_type(type, protocol);
    if (err == 0) {
        *out = new_vnode(new_sock(type));
    }
    return err;
}

int unix_socket_pair(int type, int protocol, struct vnode *out[2])
{
    int err = check_type(type, protocol);
    if (err != 0) {
        return err;
    }
    struct unix_sock *a = new_sock(type);
    struct unix_sock *b = new_sock(type);
    a->peer = b;
    b->peer = a;
    a->refs++;
    b->refs++;
    a->base.peer_cred = b->base.peer_cred = current_cred(true);
    out[0] = new_vnode(a);
    out[1] = new_vnode(b);
    return 0;
}

// Close a socket and move its unread messages to `unread`. The caller drops the vnode of its
// address. `refused` marks a connection that was never accepted.
static void close_locked(struct unix_sock *s, bool refused, struct unix_msg **unread)
{
    s->closed = true;
    s->shut = SHUT_RCV | SHUT_SND;
    for (struct unix_sock **pp = &bound; *pp; pp = &(*pp)->next_bound) {
        if (*pp == s) {
            *pp = s->next_bound;
            break;
        }
    }
    struct unix_sock *peer = s->peer;
    if (peer && is_connected_type(s)) {
        peer->shut = SHUT_RCV | SHUT_SND;
        if (s->head || refused) {
            peer->base.error = ECONNRESET;
        }
        proc_wakeup_io(peer);
    }
    set_peer_locked(s, NULL);
    while (s->pending) {
        struct unix_sock *child = s->pending;
        s->pending = child->next_pending;
        close_locked(child, true, unread);
    }
    if (s->head) {
        uncharge_list_locked(s->head);
        s->tail->next = *unread;
        *unread = s->head;
        s->head = s->tail = NULL;
        s->queued = 0;
    }
    proc_wakeup_io(s);
    put_sock_locked(s);
}

static void unix_release(struct vnode *vn)
{
    struct unix_sock *s = (struct unix_sock *)vn->priv;
    struct vnode *node = s->node;
    struct unix_msg *unread = NULL;
    spin_lock(&unix_lock);
    s->vn = NULL;
    close_locked(s, false, &unread);
    spin_unlock(&unix_lock);
    discard(unread);
    vnode_put(node);
    kfree(vn);
}

// ===== Garbage collection =====
//
// Sockets can refer to each other through descriptors in their queues. Once programs have closed
// all other descriptors of such sockets, nothing can receive those messages, and the sockets keep
// each other alive. After each close of a descriptor whose file stays referenced, the collector
// looks for sockets that are only referenced from queues: a candidate is a socket whose files are
// referenced from queues only. Candidates referenced from the queue of a socket that is not a
// candidate, or of a candidate found reachable this way, are reachable. The queues of the others
// are emptied, which releases them. Every step runs under `unix_lock`, so no message can be
// received meanwhile, and a file that only queues refer to cannot gain references.

struct gc_ref {
    struct file *file;
    struct unix_sock *holder; // Whose queue refers to the file
};

static struct unix_sock *sock_of(const struct file *f)
{
    return f->vnode->ops == &unix_vnode_ops ? (struct unix_sock *)f->vnode->priv : NULL;
}

// Collect the descriptors in all queues into `refs`, or count them if there is not enough room.
static size_t collect_refs_locked(struct gc_ref *refs, size_t room)
{
    size_t n = 0;
    for (struct unix_sock *s = all_socks; s; s = s->next_all) {
        s->gc_owner = s;
    }
    for (struct unix_sock *s = all_socks; s; s = s->next_all) {
        for (struct unix_sock *child = s->pending; child; child = child->next_pending) {
            child->gc_owner = s; // Belongs to the listener until accepted
        }
    }
    for (struct unix_sock *s = all_socks; s; s = s->next_all) {
        for (const struct unix_msg *msg = s->head; msg; msg = msg->next) {
            for (int i = 0; i < msg->nfiles; i++, n++) {
                if (n < room) {
                    refs[n] = (struct gc_ref){msg->files[i], s->gc_owner};
                }
            }
        }
    }
    return n;
}

static uintptr_t ref_key(const struct gc_ref *r, bool by_holder)
{
    return by_holder ? (uintptr_t)r->holder : (uintptr_t)r->file;
}

static void sort_refs(struct gc_ref *refs, size_t n, bool by_holder)
{
    for (size_t gap = n / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < n; i++) {
            struct gc_ref r = refs[i];
            size_t j = i;
            for (; j >= gap && ref_key(&refs[j - gap], by_holder) > ref_key(&r, by_holder); j -= gap) {
                refs[j] = refs[j - gap];
            }
            refs[j] = r;
        }
    }
}

// Mark the sockets that can be reached, and move the queues of the others to `unread`.
static void collect_locked(struct gc_ref *refs, size_t n, struct unix_msg **unread)
{
    for (struct unix_sock *s = all_socks; s; s = s->next_all) {
        s->gc_queued = s->gc_file_refs = s->gc_files = 0;
    }
    sort_refs(refs, n, false);
    for (size_t i = 0, j; i < n; i = j) {
        for (j = i; j < n && refs[j].file == refs[i].file; j++) {
        }
        struct unix_sock *t = sock_of(refs[i].file);
        if (t) {
            t->gc_queued += (long)(j - i);
            t->gc_file_refs += __atomic_load_n(&refs[i].file->refcount, __ATOMIC_ACQUIRE);
            t->gc_files++;
        }
    }
    for (struct unix_sock *s = all_socks; s; s = s->next_all) {
        // Every file of a socket holds one vnode reference, so this tells that queues refer to
        // all of its files.
        s->gc_candidate = s->vn && s->gc_queued > 0 && s->gc_file_refs == s->gc_queued &&
                          s->gc_files == __atomic_load_n(&s->vn->refcount, __ATOMIC_ACQUIRE);
        s->gc_reachable = !s->gc_candidate;
        s->gc_first = s->gc_count = 0;
    }
    sort_refs(refs, n, true);
    for (size_t i = 0; i < n; i++) {
        struct unix_sock *h = refs[i].holder;
        if (h->gc_count++ == 0) {
            h->gc_first = i;
        }
    }
    struct unix_sock *work = NULL;
    for (struct unix_sock *s = all_socks; s; s = s->next_all) {
        if (s->gc_reachable && s->gc_count > 0) {
            s->gc_next = work;
            work = s;
        }
    }
    while (work) {
        struct unix_sock *h = work;
        work = h->gc_next;
        for (size_t i = h->gc_first; i < h->gc_first + h->gc_count; i++) {
            struct unix_sock *t = sock_of(refs[i].file);
            if (t && !t->gc_reachable) {
                t->gc_reachable = true;
                t->gc_next = work;
                work = t;
            }
        }
    }
    for (struct unix_sock *s = all_socks; s; s = s->next_all) {
        struct unix_sock *owner = s->gc_owner;
        if (!owner->gc_reachable && s->head) {
            uncharge_list_locked(s->head);
            s->tail->next = *unread;
            *unread = s->head;
            s->head = s->tail = NULL;
            s->queued = 0;
        }
    }
}

static void unix_gc(void)
{
    struct gc_ref *refs = NULL;
    size_t room = 0;
    struct unix_msg *unread = NULL;
    spin_lock(&unix_lock);
    if (gc_running || collecting || queued_files == 0) { // Closing collected descriptors comes back here
        spin_unlock(&unix_lock);
        return;
    }
    gc_running = true;
    size_t n;
    while ((n = collect_refs_locked(refs, room)) > room) {
        spin_unlock(&unix_lock);
        kfree(refs);
        room = n + n / 2;
        refs = (struct gc_ref *)kmalloc(room * sizeof(*refs));
        spin_lock(&unix_lock);
    }
    if (n > 0) {
        collect_locked(refs, n, &unread);
    }
    gc_running = false;
    spin_unlock(&unix_lock);
    kfree(refs);
    discard(unread);
}

// ===== Connections =====

static int unix_listen(struct socket *so, int backlog)
{
    struct unix_sock *s = to_unix(so);
    if (!is_connected_type(s)) {
        return -EOPNOTSUPP;
    }
    spin_lock(&unix_lock);
    int err = s->addr.len == 0 || s->peer ? -EINVAL : 0;
    if (err == 0) {
        s->listening = true;
        s->backlog = backlog < 0 || backlog > BACKLOG_MAX ? BACKLOG_MAX : backlog;
        s->base.peer_cred = current_cred(true); // What clients see as their peer
        proc_wakeup_io(s);
    }
    spin_unlock(&unix_lock);
    return err;
}

static bool unix_is_listening(struct socket *so)
{
    return to_unix(so)->listening;
}

static int unix_accept(struct socket *so, int flags, uint64_t deadline, struct vnode **out)
{
    struct unix_sock *s = to_unix(so);
    struct unix_sock *child = NULL;
    int err = is_connected_type(s) ? 0 : -EOPNOTSUPP;
    spin_lock(&unix_lock);
    while (err == 0 && !(child = s->pending)) {
        // Shutting a listening socket down makes accept() fail.
        err = !s->listening || (s->shut & SHUT_RCV) ? -EINVAL : socket_wait(s, &unix_lock, flags, deadline);
    }
    if (err == 0) {
        s->pending = child->next_pending;
        child->next_pending = NULL;
        s->npending--;
        proc_wakeup_io(s); // connect() may be waiting for room in the backlog
    }
    spin_unlock(&unix_lock);
    if (err == 0) {
        *out = new_vnode(child);
    }
    return err;
}

static void add_connection_locked(struct unix_sock *s, struct unix_sock *listener, struct unix_sock *child)
{
    child->addr = listener->addr;
    child->base.peer_cred = current_cred(true);
    s->base.peer_cred = listener->base.peer_cred;
    set_peer_locked(child, s);
    set_peer_locked(s, child);
    struct unix_sock **pp = &listener->pending;
    while (*pp) {
        pp = &(*pp)->next_pending;
    }
    *pp = child;
    listener->npending++;
    proc_wakeup_io(listener);
}

static int connect_stream(struct unix_sock *s, const struct vnode *node, const struct socket_addr *addr,
                          int flags, uint64_t deadline)
{
    struct unix_sock *child = new_sock(s->base.type);
    struct unix_sock *listener = NULL;
    int err = 0;
    spin_lock(&unix_lock);
    for (;;) {
        err = s->listening ? -EINVAL : s->peer ? -EISCONN : find_target_locked(s, node, addr, &listener);
        if (err == 0 && (!listener->listening || (listener->shut & SHUT_RCV))) {
            err = -ECONNREFUSED;
        }
        if (err != 0) {
            break;
        }
        if (listener->npending <= listener->backlog) {
            add_connection_locked(s, listener, child);
            child = NULL;
            break;
        }
        err = socket_wait(listener, &unix_lock, flags, deadline);
        if (err != 0) {
            break;
        }
    }
    if (child) {
        put_sock_locked(child);
    }
    spin_unlock(&unix_lock);
    return err;
}

// Datagram sockets that are connected to another socket only accept messages from that one.
static bool accepts_from(const struct unix_sock *to, const struct unix_sock *from)
{
    return !to->peer || to->peer == from;
}

static int connect_dgram(struct unix_sock *s, const struct vnode *node, const struct socket_addr *addr)
{
    struct unix_sock *target = NULL;
    spin_lock(&unix_lock);
    int err = addr->family == AF_UNSPEC ? 0 : find_target_locked(s, node, addr, &target);
    if (err == 0 && target && !accepts_from(target, s)) {
        err = -EPERM;
    }
    if (err == 0) {
        set_peer_locked(s, target);
        proc_wakeup_io(s);
    }
    spin_unlock(&unix_lock);
    return err;
}

static int unix_connect(struct socket *so, const struct socket_addr *addr, int flags, uint64_t deadline)
{
    struct unix_sock *s = to_unix(so);
    struct vnode *node = NULL;
    bool disconnect = addr->family == AF_UNSPEC && !is_connected_type(s);
    int err = disconnect ? 0 : resolve(addr, &node);
    if (err == 0) {
        err = is_connected_type(s) ? connect_stream(s, node, addr, flags, deadline)
                                   : connect_dgram(s, node, addr);
        vnode_put(node);
    }
    return err;
}

static int unix_shutdown(struct socket *so, int how)
{
    struct unix_sock *s = to_unix(so);
    spin_lock(&unix_lock);
    s->shut |= how;
    if (s->peer) {
        if (is_connected_type(s)) {
            s->peer->shut |= ((how & SHUT_RCV) ? SHUT_SND : 0) | ((how & SHUT_SND) ? SHUT_RCV : 0);
        }
        proc_wakeup_io(s->peer); // Threads sending from this socket sleep there
    }
    proc_wakeup_io(s);
    spin_unlock(&unix_lock);
    return 0;
}

// ===== Sending =====

// Find the socket that receives a message from `s`, and check that it can.
static int find_receiver_locked(struct unix_sock *s, const struct vnode *node,
                                const struct socket_addr *addr, struct unix_sock **out)
{
    *out = s->peer;
    if (is_connected_type(s)) {
        return !s->peer ? -ENOTCONN : (s->shut & SHUT_SND) || (s->peer->shut & SHUT_RCV) ? -EPIPE : 0;
    }
    if (s->shut & SHUT_SND) {
        return -EPIPE;
    }
    if (addr->len) {
        int err = find_target_locked(s, node, addr, out);
        if (err != 0) {
            return err;
        }
    } else if (!s->peer) {
        return -ENOTCONN;
    } else if (s->peer->closed) {
        set_peer_locked(s, NULL);
        return -ECONNREFUSED;
    }
    return !accepts_from(*out, s) ? -EPERM : ((*out)->shut & SHUT_RCV) ? -EPIPE : 0;
}

static ssize_t unix_send(struct socket *so, const void *buf, size_t len, struct socket_msg *m)
{
    struct unix_sock *s = to_unix(so);
    struct vnode *node = NULL;
    int err = 0;
    if (m->addr.len && so->type == SOCK_STREAM) {
        return s->peer ? -EISCONN : -EOPNOTSUPP;
    }
    if (pmm_free_pages() < MIN_FREE_PAGES) {
        return -ENOMEM;
    }
    if (m->addr.len && so->type == SOCK_DGRAM) {
        err = resolve(&m->addr, &node);
        if (err != 0) {
            return err;
        }
    }
    struct unix_msg *msg = (struct unix_msg *)kmalloc(sizeof(*msg) + len);
    memset(msg, 0, sizeof(*msg));
    memcpy(msg->data, buf, len);
    msg->len = len;
    msg->cred = m->has_cred ? m->cred : current_cred(false);

    struct unix_sock *to = NULL;
    spin_lock(&unix_lock);
    while ((err = find_receiver_locked(s, node, &m->addr, &to)) == 0 && !has_room(s, to) &&
           (err = socket_wait(to, &unix_lock, m->flags, m->deadline)) == 0) {
    }
    if (err == 0 && (len > 0 || so->type != SOCK_STREAM)) {
        err = charge_locked(msg, m->nfiles);
    }
    if (err == 0 && (len > 0 || so->type != SOCK_STREAM)) {
        msg->from = s->addr;
        msg->files = m->files;
        msg->nfiles = m->nfiles;
        m->files = NULL;
        m->nfiles = 0;
        push_locked(to, msg);
        msg = NULL;
    }
    spin_unlock(&unix_lock);
    kfree(msg);
    vnode_put(node);
    return err != 0 ? err : (ssize_t)len;
}

// ===== Receiving =====

static bool same_cred(const struct ucred *a, const struct ucred *b)
{
    return a->pid == b->pid && a->uid == b->uid && a->gid == b->gid;
}

static void take_files(struct socket_msg *m, struct unix_msg *msg, bool peek)
{
    m->files = msg->files;
    m->nfiles = msg->nfiles;
    if (peek && msg->nfiles > 0) {
        m->files = (struct file **)kmalloc((size_t)msg->nfiles * sizeof(*m->files));
        for (int i = 0; i < msg->nfiles; i++) {
            m->files[i] = vfs_dup(msg->files[i]);
        }
    } else {
        queued_files -= msg->nfiles; // The caller holds unix_lock
        uncharge_files_locked(msg);
        msg->files = NULL;
        msg->nfiles = 0;
    }
}

// Copy from the queue, which is not empty. Messages that were read completely move to `read`.
static size_t read_queue_locked(struct unix_sock *s, uint8_t *buf, size_t len, struct socket_msg *m,
                                struct unix_msg **read)
{
    bool stream = s->base.type == SOCK_STREAM;
    bool peek = (m->flags & MSG_PEEK) != 0;
    size_t done = 0;
    struct unix_msg *next;
    for (struct unix_msg *msg = s->head; msg; msg = next) {
        next = msg->next;
        if (s->base.passcred) {
            if (m->has_cred && !same_cred(&m->cred, &msg->cred)) {
                break; // Never mix data from different senders
            }
            m->cred = msg->cred;
            m->has_cred = true;
        }
        m->addr = msg->from;
        take_files(m, msg, peek);

        size_t left = msg->len - msg->pos;
        size_t n = left < len - done ? left : len - done;
        memcpy(buf + done, msg->data + msg->pos, n);
        done += n;
        if (!stream && n < left) {
            m->out_flags |= MSG_TRUNC;
            done = (m->flags & MSG_TRUNC) ? left : n;
        }
        if (!peek) {
            msg->pos += n;
            if (!stream || n == left) {
                pop_locked(s);
                msg->next = *read;
                *read = msg;
            }
        }
        if (!stream || m->nfiles > 0 || done == len) {
            break;
        }
    }
    return done;
}

static ssize_t unix_recv(struct socket *so, void *buf, size_t len, struct socket_msg *m)
{
    struct unix_sock *s = to_unix(so);
    struct unix_msg *read = NULL;
    ssize_t ret = 0;
    spin_lock(&unix_lock);
    if (is_connected_type(s) && !s->peer) {
        ret = -ENOTCONN;
    }
    while (ret == 0 && !s->head) {
        if (so->error) {
            ret = -so->error;
            so->error = 0;
        } else if (s->shut & SHUT_RCV) {
            break;
        } else {
            ret = socket_wait(s, &unix_lock, m->flags, m->deadline);
        }
    }
    if (ret == 0 && s->head) {
        ret = (ssize_t)read_queue_locked(s, (uint8_t *)buf, len, m, &read);
    }
    spin_unlock(&unix_lock);
    while (read) {
        struct unix_msg *next = read->next;
        kfree(read); // Its files belong to `m` now
        read = next;
    }
    return ret;
}

// ===== poll() and ioctl() =====

static short unix_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    const struct unix_sock *s = (const struct unix_sock *)vn->priv;
    short revents = 0;
    spin_lock(&unix_lock);
    poll_register(s);
    if (s->peer) {
        poll_register(s->peer); // Senders from s wait for room there
    }
    if (s->head || s->pending || (s->shut & SHUT_RCV)) {
        revents |= POLLIN;
    }
    if (s->shut & SHUT_RCV) {
        revents |= POLLRDHUP;
    }
    if (s->shut == (SHUT_RCV | SHUT_SND) || (is_connected_type(s) && !s->peer && !s->listening)) {
        revents |= POLLHUP;
    }
    if (s->base.error) {
        revents |= POLLERR;
    }
    // Also ready if a send would fail at once
    if (!s->listening && (!s->peer || (s->shut & SHUT_SND) || (s->peer->shut & SHUT_RCV) || has_room(s, s->peer))) {
        revents |= POLLOUT;
    }
    spin_unlock(&unix_lock);
    return (short)(revents & (events | POLLHUP | POLLERR));
}

static int unix_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    const struct unix_sock *s = (const struct unix_sock *)vn->priv;
    if (req != FIONREAD) {
        return -ENOTTY;
    }
    // All bytes of a stream, or the size of the next message
    size_t n = 0;
    spin_lock(&unix_lock);
    bool listening = s->listening;
    for (const struct unix_msg *msg = s->head; msg; msg = s->base.type == SOCK_STREAM ? msg->next : NULL) {
        n += msg->len - msg->pos;
    }
    spin_unlock(&unix_lock);
    return listening ? -EINVAL : socket_int_to_user(arg_va, (int32_t)n);
}

// Garbage can only appear when the last outside reference to a socket that is itself in a queue
// goes, so other closes skip the collection. Each system call on a socket drops a reference at its
// end, and a collection walks every queued descriptor under unix_lock.
static bool unix_unref_wanted(struct vnode *vn)
{
    const struct unix_sock *s = (const struct unix_sock *)vn->priv;
    return __atomic_load_n(&s->inflight, __ATOMIC_RELAXED) > 0;
}

static const struct vnode_ops unix_vnode_ops = {
    .poll = unix_poll,
    .ioctl = unix_ioctl,
    .release = unix_release,
    .unref = unix_gc,
    .unref_wanted = unix_unref_wanted,
};

static const struct socket_ops unix_ops = {
    .bind = unix_bind,
    .listen = unix_listen,
    .accept = unix_accept,
    .connect = unix_connect,
    .getname = unix_getname,
    .shutdown = unix_shutdown,
    .is_listening = unix_is_listening,
    .send = unix_send,
    .recv = unix_recv,
};
