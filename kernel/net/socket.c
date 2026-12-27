// FILE: kernel/net/socket.c
// Socket system calls, dispatched to the AF_INET and AF_UNIX address families

#include "socket.h"
#include "kernel.h"
#include "mm.h"
#include "port.h"
#include "proc.h"
#include "syscall.h"
#include "trap.h"
#include "vfs.h"

#define STREAM_CHUNK    16384U // Stream data is transferred in pieces of this size
#define SOCKET_BUF_MIN  4096
#define SOCKET_BUF_INIT 65536
#define SOCKET_BUF_MAX  262144
#define MAX_RW_COUNT    0x7ffff000UL
#define UIO_MAXIOV      1024
#define SCM_MAX_FD      253
#define CONTROL_MAX     16384U

#define SOL_SOCKET      1
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_DONTROUTE    5
#define SO_BROADCAST    6
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_OOBINLINE    10
#define SO_LINGER       13
#define SO_BINDTODEVICE 25
#define SO_ATTACH_FILTER 26
#define SO_REUSEPORT    15
#define SO_PASSCRED     16
#define SO_PEERCRED     17
#define SO_RCVTIMEO     20
#define SO_SNDTIMEO     21
#define SO_ACCEPTCONN   30
#define SO_PROTOCOL     38
#define SO_DOMAIN       39
#define IPPROTO_TCP     6
#define TCP_NODELAY     1

#define SCM_RIGHTS      1
#define SCM_CREDENTIALS 2

struct msghdr {
    vaddr_t name;
    uint32_t namelen;
    vaddr_t iov;
    size_t iovlen;
    vaddr_t control;
    size_t controllen;
    uint32_t flags;
};

struct mmsghdr {
    struct msghdr hdr;
    uint32_t len;
};

struct cmsghdr {
    size_t len; // Including this header
    int32_t level;
    int32_t type;
};

struct timeval {
    int64_t sec;
    int64_t usec;
};

static bool from_user(void *dst, vaddr_t va, size_t len)
{
    return copy_from_user(proc_current()->root_pt, dst, va, len);
}

static bool to_user(vaddr_t va, const void *src, size_t len)
{
    return copy_to_user(proc_current()->root_pt, va, src, len);
}

int socket_int_to_user(vaddr_t arg_va, int32_t value)
{
    return to_user(arg_va, &value, sizeof(value)) ? 0 : -EFAULT;
}

// ===== Helpers for the address families =====

void socket_init(struct socket *s, const struct socket_ops *ops, int domain, int type, int protocol)
{
    s->ops = ops;
    s->domain = domain;
    s->type = type;
    s->protocol = protocol;
    s->sndbuf = s->rcvbuf = SOCKET_BUF_INIT;
    s->peer_cred = (struct ucred){.pid = 0, .uid = ~0U, .gid = ~0U};
}

struct vnode *socket_vnode(struct socket *s, const struct vnode_ops *ops)
{
    static uint64_t next_ino = 0x100000UL;
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    vnode_init(vn, S_IFSOCK | 0777);
    vn->dev = DEV_SOCKET;
    vn->ino = __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    vn->nlink = 1;
    vn->ops = ops;
    vn->priv = s;
    return vn;
}

int socket_wait(const void *chan, struct spinlock *lk, int flags, uint64_t deadline)
{
    if (flags & MSG_DONTWAIT) {
        return -EAGAIN;
    }
    int err = proc_sleep(chan, lk, deadline, true);
    // A restarted call would start its timeout again, so calls with one are not restarted.
    return err == 0 ? 0 : err == -ETIMEDOUT ? -EAGAIN : deadline ? -EINTR : -ERESTARTSYS;
}

// ===== Descriptors, addresses, and vectors =====

static inline bool sock_in_cap_mode(void)
{
    const struct process *p = proc_current();
    return p && p->group && p->group->cap_mode;
}

static int get_socket_cap(int fd, uint64_t need, struct file **out_file, struct socket **out)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f || (f->flags & O_PATH)) {
        return -EBADF;
    }
    if (f->vnode->type != VNODE_SOCKET || f->vnode->dev != DEV_SOCKET) {
        return -ENOTSOCK;
    }
    uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
    if ((rights & need) != need) {
        return -ENOTCAPABLE;
    }
    *out_file = f;
    *out = (struct socket *)f->vnode->priv;
    return 0;
}

static int install_rights(struct vnode *vn, int flags, uint64_t rights)
{
    struct file *f = vfs_file_from_vnode(vn, O_RDWR | (flags & SOCK_NONBLOCK));
    f->rights &= rights;
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

static int install(struct vnode *vn, int flags)
{
    return install_rights(vn, flags, CAP_ALL);
}

static int file_flags(const struct file *f)
{
    return (f->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0;
}

static uint64_t deadline_in(uint64_t us)
{
    return us ? monotonic_ns() + us * 1000UL : 0;
}

static int get_addr(struct socket_addr *addr, vaddr_t va, uint32_t len)
{
    if (len < sizeof(addr->family) || len > sizeof(addr->raw)) {
        return -EINVAL;
    }
    memset(addr, 0, sizeof(*addr));
    addr->len = len;
    return from_user(addr->raw, va, len) ? 0 : -EFAULT;
}

// Store an address, truncated to the caller's buffer, and its full length.
static int put_addr(const struct socket_addr *addr, vaddr_t va, uint32_t room, vaddr_t len_va)
{
    if ((int32_t)room < 0) {
        return -EINVAL;
    }
    uint32_t n = addr->len < room ? addr->len : room;
    return to_user(va, addr->raw, n) && to_user(len_va, &addr->len, sizeof(addr->len)) ? 0 : -EFAULT;
}

static int put_addr_ptr(const struct socket_addr *addr, vaddr_t va, vaddr_t len_va)
{
    uint32_t room = 0;
    return from_user(&room, len_va, sizeof(room)) ? put_addr(addr, va, room, len_va) : -EFAULT;
}

struct user_buf {
    struct iovec *iov;
    size_t count;
    size_t index; // Position of the next copy
    size_t offset;
    size_t total;
    bool kernel; // iov_base points into the kernel, as for sendfile()
};

static int get_iovec(struct user_buf *ub, vaddr_t iov_va, size_t count)
{
    memset(ub, 0, sizeof(*ub));
    if (count == 0) {
        return 0;
    }
    ub->iov = (struct iovec *)kmalloc(count * sizeof(*ub->iov));
    ub->count = count;
    int err = from_user(ub->iov, iov_va, count * sizeof(*ub->iov)) ? 0 : -EFAULT;
    for (size_t i = 0; i < count && err == 0; i++) {
        if ((int64_t)ub->iov[i].iov_len < 0) {
            err = -EINVAL;
        } else if (ub->iov[i].iov_len > MAX_RW_COUNT - ub->total) {
            ub->iov[i].iov_len = MAX_RW_COUNT - ub->total;
        }
        ub->total += ub->iov[i].iov_len;
    }
    if (err != 0) {
        kfree(ub->iov);
    }
    return err;
}

static bool copy_user_buf(struct user_buf *ub, uint8_t *buf, size_t len, bool store)
{
    while (len > 0 && ub->index < ub->count) {
        const struct iovec *iov = &ub->iov[ub->index];
        size_t n = iov->iov_len - ub->offset < len ? iov->iov_len - ub->offset : len;
        vaddr_t va = iov->iov_base + ub->offset;
        if (ub->kernel && n > 0) {
            if (store) {
                memcpy((void *)(uintptr_t)va, buf, n);
            } else {
                memcpy(buf, (const void *)(uintptr_t)va, n);
            }
        } else if (n > 0 && !(store ? to_user(va, buf, n) : from_user(buf, va, n))) {
            return false;
        }
        buf += n;
        len -= n;
        ub->offset += n;
        if (ub->offset == iov->iov_len) {
            ub->index++;
            ub->offset = 0;
        }
    }
    return true;
}

// ===== Sending and receiving =====

static void drop_files(struct socket_msg *m)
{
    for (int i = 0; i < m->nfiles; i++) {
        vfs_close(m->files[i]);
    }
    kfree(m->files);
    m->files = NULL;
    m->nfiles = 0;
}

static ssize_t send_data(struct socket *s, struct user_buf *ub, struct socket_msg *m)
{
    bool stream = s->type == SOCK_STREAM;
    if (!stream && ub->total > (size_t)s->sndbuf) {
        return -EMSGSIZE;
    }
    size_t chunk = stream && ub->total > STREAM_CHUNK ? STREAM_CHUNK : ub->total;
    uint8_t sbuf[512];
    uint8_t *kbuf = chunk < sizeof(sbuf) ? sbuf : (uint8_t *)kmalloc(chunk + 1);
    size_t done = 0;
    ssize_t err = 0;
    m->deadline = deadline_in(s->sndtimeo);
    do {
        size_t n = ub->total - done < chunk ? ub->total - done : chunk;
        if (!copy_user_buf(ub, kbuf, n, false)) {
            err = -EFAULT;
            break;
        }
        err = s->ops->send(s, kbuf, n, m);
        if (err < 0) {
            break;
        }
        done += (size_t)err;
        if ((size_t)err < n) {
            break;
        }
    } while (done < ub->total);
    if (kbuf != sbuf) {
        kfree(kbuf);
    }
    if (done > 0) {
        return (ssize_t)done;
    }
    if (err == -EPIPE && stream && !(m->flags & MSG_NOSIGNAL)) {
        struct process *p = proc_current();
        proc_send_thread_signal(p->tgid, p->pid, SIGPIPE);
    }
    return err;
}

static ssize_t recv_data(struct socket *s, struct user_buf *ub, struct socket_msg *m)
{
    bool stream = s->type == SOCK_STREAM;
    if (stream && ub->total == 0) {
        return 0;
    }
    size_t limit = stream ? STREAM_CHUNK : SOCKET_BUF_MAX;
    size_t chunk = ub->total < limit ? ub->total : limit;
    uint8_t sbuf[512];
    uint8_t *kbuf = chunk < sizeof(sbuf) ? sbuf : (uint8_t *)kmalloc(chunk + 1);
    size_t done = 0;
    ssize_t err = 0;
    m->deadline = deadline_in(s->rcvtimeo);
    do {
        size_t room = ub->total - done < chunk ? ub->total - done : chunk;
        err = s->ops->recv(s, kbuf, room, m);
        if (err <= 0) {
            break;
        }
        if (!copy_user_buf(ub, kbuf, (size_t)err < room ? (size_t)err : room, true)) {
            err = -EFAULT;
            break;
        }
        done += (size_t)err;
    } while (stream && (m->flags & MSG_WAITALL) && !(m->flags & MSG_PEEK) && m->nfiles == 0 && done < ub->total);
    if (kbuf != sbuf) {
        kfree(kbuf);
    }
    return done > 0 ? (ssize_t)done : err;
}

static long transfer(struct file *f, struct user_buf *ub, bool write)
{
    struct socket *s = (struct socket *)f->vnode->priv;
    struct socket_msg m;
    memset(&m, 0, sizeof(m));
    m.flags = file_flags(f);
    // Like Linux, an empty read() succeeds at once while an empty write() sends an empty message.
    long ret = write ? send_data(s, ub, &m) : ub->total == 0 ? 0 : recv_data(s, ub, &m);
    drop_files(&m);
    return ret;
}

long socket_rw(struct file *f, vaddr_t buf_va, size_t len, bool write)
{
    struct iovec iov = {.iov_base = buf_va, .iov_len = len < MAX_RW_COUNT ? len : MAX_RW_COUNT};
    struct user_buf ub = {.iov = &iov, .count = 1, .total = iov.iov_len};
    return transfer(f, &ub, write);
}

long socket_write_kernel(struct file *f, const void *buf, size_t len)
{
    struct iovec iov = {.iov_base = (vaddr_t)(uintptr_t)buf, .iov_len = len < MAX_RW_COUNT ? len : MAX_RW_COUNT};
    struct user_buf ub = {.iov = &iov, .count = 1, .total = iov.iov_len, .kernel = true};
    return transfer(f, &ub, true);
}

long socket_rwv(struct file *f, vaddr_t iov_va, int iovcnt, bool write)
{
    struct user_buf ub;
    long ret = get_iovec(&ub, iov_va, (size_t)iovcnt);
    if (ret == 0) {
        ret = transfer(f, &ub, write);
        kfree(ub.iov);
    }
    return ret;
}

long sys_sendto(int fd, vaddr_t buf_va, size_t len, int flags, vaddr_t dest_va, uint32_t addrlen)
{
    if (sock_in_cap_mode() && dest_va != 0) {
        return -ECAPMODE;
    }
    struct file *f;
    struct socket *s;
    long ret = get_socket_cap(fd, CAP_WRITE, &f, &s);
    if (ret != 0) {
        return ret;
    }
    struct iovec iov = {.iov_base = buf_va, .iov_len = len < MAX_RW_COUNT ? len : MAX_RW_COUNT};
    struct user_buf ub = {.iov = &iov, .count = 1, .total = iov.iov_len};
    struct socket_msg m;
    memset(&m, 0, sizeof(m));
    m.flags = flags | file_flags(f);
    ret = dest_va ? get_addr(&m.addr, dest_va, addrlen) : 0;
    if (ret == 0) {
        ret = send_data(s, &ub, &m);
    }
    return ret;
}

long sys_recvfrom(int fd, vaddr_t buf_va, size_t len, int flags, vaddr_t src_va, vaddr_t addrlen_va)
{
    struct file *f;
    struct socket *s;
    long ret = get_socket_cap(fd, CAP_READ, &f, &s);
    if (ret != 0) {
        return ret;
    }
    struct iovec iov = {.iov_base = buf_va, .iov_len = len < MAX_RW_COUNT ? len : MAX_RW_COUNT};
    struct user_buf ub = {.iov = &iov, .count = 1, .total = iov.iov_len};
    struct socket_msg m;
    memset(&m, 0, sizeof(m));
    m.flags = flags | file_flags(f);
    ret = recv_data(s, &ub, &m);
    if (ret >= 0 && src_va) {
        int err = put_addr_ptr(&m.addr, src_va, addrlen_va);
        ret = err != 0 ? err : ret;
    }
    drop_files(&m);
    return ret;
}

// ===== Control messages =====

static int add_files(struct socket_msg *m, const int32_t *fds, size_t count)
{
    if (count > (size_t)(SCM_MAX_FD - m->nfiles)) {
        return -EINVAL;
    }
    if (count > 0 && !m->files) {
        m->files = (struct file **)kmalloc(SCM_MAX_FD * sizeof(*m->files));
    }
    for (size_t i = 0; i < count; i++) {
        struct file *f = proc_fd_ref(fds[i]);
        if (!f) {
            return -EBADF;
        }
        if (port_is_receive_right(f)) {
            vfs_close(f);
            return -EINVAL; // Receive rights move only by fork and exec (docs/ports.md)
        }
        m->files[m->nfiles++] = f;
    }
    return 0;
}

static int check_cred(const struct ucred *c)
{
    const struct proc_group *g = proc_current()->group;
    bool ok = g->euid == 0 ||
              (c->pid == g->tgid && (c->uid == g->uid || c->uid == g->euid || c->uid == g->suid) &&
               (c->gid == g->gid || c->gid == g->egid || c->gid == g->sgid));
    return ok ? 0 : -EPERM;
}

static int parse_control(struct socket_msg *m, const uint8_t *ctl, size_t len)
{
    for (size_t pos = 0; pos + sizeof(struct cmsghdr) <= len;) {
        const struct cmsghdr *c = (const struct cmsghdr *)(const void *)(ctl + pos);
        if (c->len < sizeof(*c) || c->len > len - pos) {
            return -EINVAL;
        }
        size_t size = c->len - sizeof(*c);
        if (c->level == SOL_SOCKET) {
            int err = -EINVAL;
            if (c->type == SCM_RIGHTS) {
                err = add_files(m, (const int32_t *)(const void *)(c + 1), size / sizeof(int32_t));
            } else if (c->type == SCM_CREDENTIALS && size == sizeof(struct ucred)) {
                memcpy(&m->cred, c + 1, sizeof(m->cred));
                m->has_cred = true;
                err = check_cred(&m->cred);
            }
            if (err != 0) {
                return err;
            }
        }
        pos += align_up(c->len, sizeof(size_t));
    }
    return 0;
}

static int get_control(struct socket_msg *m, const struct msghdr *h)
{
    if (h->controllen == 0) {
        return 0;
    }
    if (h->controllen > CONTROL_MAX) {
        return -ENOBUFS;
    }
    uint8_t *ctl = (uint8_t *)kmalloc(h->controllen);
    int err = from_user(ctl, h->control, h->controllen) ? parse_control(m, ctl, h->controllen) : -EFAULT;
    kfree(ctl);
    return err;
}

struct control_out {
    vaddr_t va;
    size_t room;
    size_t used;
};

// Finish a control message of `size` data bytes whose data has been stored already.
static bool end_control(struct control_out *out, int type, size_t size)
{
    struct cmsghdr c = {.len = sizeof(c) + size, .level = SOL_SOCKET, .type = type};
    if (!to_user(out->va + out->used, &c, sizeof(c))) {
        return false;
    }
    size_t space = align_up(c.len, sizeof(size_t));
    out->used = space < out->room - out->used ? out->used + space : out->room;
    return true;
}

static bool put_cred(struct socket_msg *m, struct control_out *out)
{
    size_t room = out->room - out->used;
    if (room < sizeof(struct cmsghdr)) {
        m->out_flags |= MSG_CTRUNC;
        return true;
    }
    size_t n = room - sizeof(struct cmsghdr);
    if (n < sizeof(m->cred)) {
        m->out_flags |= MSG_CTRUNC;
    } else {
        n = sizeof(m->cred);
    }
    return to_user(out->va + out->used + sizeof(struct cmsghdr), &m->cred, n) &&
           end_control(out, SCM_CREDENTIALS, n);
}

// Install as many received files as there is room for. The caller drops the others.
static bool put_files(struct socket_msg *m, struct control_out *out)
{
    struct process *p = proc_current();
    size_t room = out->room - out->used;
    size_t max = room > sizeof(struct cmsghdr) ? (room - sizeof(struct cmsghdr)) / sizeof(int32_t) : 0;
    vaddr_t data = out->va + out->used + sizeof(struct cmsghdr);
    size_t n = 0;
    bool ok = true;
    while (n < max && n < (size_t)m->nfiles) {
        struct file *f = vfs_dup(m->files[n]);
        int32_t fd = proc_fd_alloc_flags(p, f, (m->flags & MSG_CMSG_CLOEXEC) ? FD_CLOEXEC : 0);
        if (fd < 0) {
            vfs_close(f);
            break;
        }
        ok = to_user(data + n * sizeof(fd), &fd, sizeof(fd));
        if (!ok) {
            proc_fd_close(p, fd);
            break;
        }
        n++;
    }
    if (n < (size_t)m->nfiles) {
        m->out_flags |= MSG_CTRUNC;
    }
    return ok && (n == 0 || end_control(out, SCM_RIGHTS, n * sizeof(int32_t)));
}

// ===== sendmsg() and recvmsg() =====

static int get_msghdr(struct msghdr *h, vaddr_t va, struct user_buf *ub)
{
    if (!from_user(h, va, sizeof(*h))) {
        return -EFAULT;
    }
    return h->iovlen > UIO_MAXIOV ? -EMSGSIZE : get_iovec(ub, h->iov, h->iovlen);
}

static long send_msg(struct file *f, struct socket *s, vaddr_t msg_va, int flags)
{
    struct msghdr h;
    struct user_buf ub;
    long ret = get_msghdr(&h, msg_va, &ub);
    if (ret != 0) {
        return ret;
    }
    if (h.name && h.namelen && sock_in_cap_mode()) {
        kfree(ub.iov);
        return -ECAPMODE;
    }
    struct socket_msg m;
    memset(&m, 0, sizeof(m));
    m.flags = flags | file_flags(f);
    if (h.name && h.namelen) {
        ret = get_addr(&m.addr, h.name, h.namelen);
    }
    if (ret == 0 && s->domain == AF_UNIX) {
        ret = get_control(&m, &h);
    }
    if (ret == 0) {
        ret = send_data(s, &ub, &m);
    }
    drop_files(&m);
    kfree(ub.iov);
    return ret;
}

static long recv_msg(struct file *f, struct socket *s, vaddr_t msg_va, int flags)
{
    struct msghdr h;
    struct user_buf ub;
    long ret = get_msghdr(&h, msg_va, &ub);
    if (ret != 0) {
        return ret;
    }
    struct socket_msg m;
    memset(&m, 0, sizeof(m));
    m.flags = flags | file_flags(f);
    ret = recv_data(s, &ub, &m);
    if (ret >= 0) {
        struct control_out out = {.va = h.control, .room = h.control ? h.controllen : 0};
        int err = h.name ? put_addr(&m.addr, h.name, h.namelen, msg_va + offsetof(struct msghdr, namelen)) : 0;
        if (err == 0 && ((m.has_cred && !put_cred(&m, &out)) || (m.nfiles > 0 && !put_files(&m, &out)))) {
            err = -EFAULT;
        }
        uint32_t out_flags = (uint32_t)m.out_flags;
        if (err == 0 && (!to_user(msg_va + offsetof(struct msghdr, controllen), &out.used, sizeof(out.used)) ||
                         !to_user(msg_va + offsetof(struct msghdr, flags), &out_flags, sizeof(out_flags)))) {
            err = -EFAULT;
        }
        ret = err != 0 ? err : ret;
    }
    drop_files(&m);
    kfree(ub.iov);
    return ret;
}

long sys_sendmsg(int fd, vaddr_t msg_va, int flags)
{
    struct file *f;
    struct socket *s;
    int err = get_socket_cap(fd, CAP_WRITE, &f, &s);
    return err != 0 ? err : send_msg(f, s, msg_va, flags);
}

long sys_recvmsg(int fd, vaddr_t msg_va, int flags)
{
    struct file *f;
    struct socket *s;
    int err = get_socket_cap(fd, CAP_READ, &f, &s);
    return err != 0 ? err : recv_msg(f, s, msg_va, flags);
}

// Store the result of message `i` of a vector.
static long put_msg_len(vaddr_t vec_va, uint32_t i, long n)
{
    uint32_t len = (uint32_t)n;
    return to_user(vec_va + i * sizeof(struct mmsghdr) + offsetof(struct mmsghdr, len), &len, sizeof(len)) ? 0 : -EFAULT;
}

long sys_sendmmsg(int fd, vaddr_t vec_va, uint32_t vlen, int flags)
{
    struct file *f;
    struct socket *s;
    long err = get_socket_cap(fd, CAP_WRITE, &f, &s);
    uint32_t done = 0;
    while (err == 0 && done < vlen && done < UIO_MAXIOV) {
        err = send_msg(f, s, vec_va + done * sizeof(struct mmsghdr), flags);
        if (err >= 0) {
            err = put_msg_len(vec_va, done, err);
        }
        done += err == 0;
    }
    return done > 0 ? (long)done : err;
}

// As on Linux, the timeout is only checked after each message.
long sys_recvmmsg(int fd, vaddr_t vec_va, uint32_t vlen, int flags, vaddr_t timeout_va)
{
    struct timespec ts = {0, 0};
    if (timeout_va && !from_user(&ts, timeout_va, sizeof(ts))) {
        return -EFAULT;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
        return -EINVAL;
    }
    uint64_t sec = ts.tv_sec < 0xffffffffL ? (uint64_t)ts.tv_sec : 0xffffffffUL;
    uint64_t deadline = deadline_in(sec * 1000000UL + (uint64_t)ts.tv_nsec / 1000UL);
    struct file *f;
    struct socket *s;
    long err = get_socket_cap(fd, CAP_READ, &f, &s);
    uint32_t done = 0;
    while (err == 0 && done < vlen && done < UIO_MAXIOV) {
        err = recv_msg(f, s, vec_va + done * sizeof(struct mmsghdr), flags & ~MSG_WAITFORONE);
        if (err >= 0) {
            err = put_msg_len(vec_va, done, err);
        }
        done += err == 0;
        if (flags & MSG_WAITFORONE) {
            flags |= MSG_DONTWAIT;
        }
        if (timeout_va && monotonic_ns() >= deadline) {
            break;
        }
    }
    return done > 0 ? (long)done : err;
}

// ===== Connections =====

static bool valid_type(int type)
{
    return (type & ~(SOCK_TYPE_MASK | SOCK_NONBLOCK | SOCK_CLOEXEC)) == 0;
}

long sys_socket(int domain, int type, int protocol)
{
    if (sock_in_cap_mode()) {
        return -ECAPMODE;
    }
    if (!valid_type(type)) {
        return -EINVAL;
    }
    struct vnode *vn = NULL;
    int base = type & SOCK_TYPE_MASK;
    int err = domain == AF_UNIX                     ? unix_socket_create(base, protocol, &vn)
              : domain == AF_INET && base == SOCK_RAW ? net_raw_create(protocol, &vn)
              : domain == AF_INET                     ? net_socket_create(base, &vn)
              : domain == AF_PACKET                   ? net_packet_create(base, protocol, &vn)
                                                      : -EAFNOSUPPORT;
    return err != 0 ? err : install(vn, type);
}

long sys_socketpair(int domain, int type, int protocol, vaddr_t fds_va)
{
    if (!valid_type(type)) {
        return -EINVAL;
    }
    if (domain != AF_UNIX) {
        return domain == AF_INET ? -EOPNOTSUPP : -EAFNOSUPPORT;
    }
    struct vnode *vn[2];
    int err = unix_socket_pair(type & SOCK_TYPE_MASK, protocol, vn);
    if (err != 0) {
        return err;
    }
    struct process *p = proc_current();
    int32_t fds[2];
    fds[0] = install(vn[0], type);
    if (fds[0] < 0) {
        vnode_put(vn[1]);
        return fds[0];
    }
    fds[1] = install(vn[1], type);
    if (fds[1] >= 0 && to_user(fds_va, fds, sizeof(fds))) {
        return 0;
    }
    proc_fd_close(p, fds[0]);
    if (fds[1] < 0) {
        return fds[1];
    }
    proc_fd_close(p, fds[1]);
    return -EFAULT;
}

long sys_bind(int fd, vaddr_t addr_va, uint32_t addrlen)
{
    if (sock_in_cap_mode()) {
        return -ECAPMODE;
    }
    struct file *f;
    struct socket *s;
    struct socket_addr addr;
    int err = get_socket_cap(fd, CAP_BIND, &f, &s);
    if (err == 0) {
        err = get_addr(&addr, addr_va, addrlen);
    }
    return err != 0 ? err : s->ops->bind(s, &addr);
}

long sys_listen(int fd, int backlog)
{
    struct file *f;
    struct socket *s;
    int err = get_socket_cap(fd, CAP_LISTEN, &f, &s);
    return err != 0 ? err : s->ops->listen(s, backlog);
}

long sys_accept(int fd, vaddr_t addr_va, vaddr_t addrlen_va, int flags)
{
    struct file *f;
    struct socket *s;
    struct vnode *vn = NULL;
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
        return -EINVAL;
    }
    int err = get_socket_cap(fd, CAP_ACCEPT, &f, &s);
    if (err == 0 && !proc_fd_available(proc_current())) {
        // Leave the connection queued, as Linux does. Another thread may still take the last
        // descriptor before install(), which then closes the connection.
        err = -EMFILE;
    }
    if (err == 0) {
        err = s->ops->accept(s, file_flags(f), deadline_in(s->rcvtimeo), &vn);
    }
    if (err != 0) {
        return err;
    }
    struct socket_addr peer = {.len = 0};
    if (addr_va) {
        struct socket *child = (struct socket *)vn->priv;
        child->ops->getname(child, &peer, true);
        err = put_addr_ptr(&peer, addr_va, addrlen_va);
        if (err != 0) {
            vnode_put(vn);
            return err;
        }
    }
    return install_rights(vn, flags, __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE));
}

long sys_connect(int fd, vaddr_t addr_va, uint32_t addrlen)
{
    if (sock_in_cap_mode()) {
        return -ECAPMODE;
    }
    struct file *f;
    struct socket *s;
    struct socket_addr addr;
    int err = get_socket_cap(fd, CAP_CONNECT, &f, &s);
    if (err == 0) {
        err = get_addr(&addr, addr_va, addrlen);
    }
    return err != 0 ? err : s->ops->connect(s, &addr, file_flags(f), deadline_in(s->sndtimeo));
}

long sys_getsockname(int fd, vaddr_t addr_va, vaddr_t addrlen_va, bool peer)
{
    struct file *f;
    struct socket *s;
    struct socket_addr addr;
    int err = get_socket_cap(fd, CAP_GETSOCKNAME, &f, &s);
    if (err == 0) {
        err = s->ops->getname(s, &addr, peer);
    }
    return err != 0 ? err : put_addr_ptr(&addr, addr_va, addrlen_va);
}

long sys_shutdown(int fd, int how)
{
    struct file *f;
    struct socket *s;
    int err = get_socket_cap(fd, CAP_SOCKOPT, &f, &s);
    if (err != 0) {
        return err;
    }
    // SHUT_RD, SHUT_WR, and SHUT_RDWR become a mask of SHUT_RCV and SHUT_SND.
    return how < 0 || how > 2 ? -EINVAL : s->ops->shutdown(s, how + 1);
}

// ===== Options =====

// Options that are accepted and reported back but change nothing.
static bool is_stored_option(int opt)
{
    return opt == SO_REUSEADDR || opt == SO_DONTROUTE || opt == SO_BROADCAST || opt == SO_KEEPALIVE ||
           opt == SO_OOBINLINE || opt == SO_REUSEPORT;
}

static bool is_tcp_nodelay(const struct socket *s, int level, int opt)
{
    return level == IPPROTO_TCP && opt == TCP_NODELAY && s->domain == AF_INET && s->type == SOCK_STREAM;
}

long sys_setsockopt(int fd, int level, int opt, vaddr_t val_va, uint32_t len)
{
    struct file *f;
    struct socket *s;
    int err = get_socket_cap(fd, CAP_SOCKOPT, &f, &s);
    if (err != 0) {
        return err;
    }
    if (level != SOL_SOCKET && !is_tcp_nodelay(s, level, opt)) {
        return -ENOPROTOOPT;
    }
    if (level == SOL_SOCKET && (opt == SO_RCVTIMEO || opt == SO_SNDTIMEO)) {
        struct timeval tv;
        if (len < sizeof(tv)) {
            return -EINVAL;
        }
        if (!from_user(&tv, val_va, sizeof(tv))) {
            return -EFAULT;
        }
        if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000) {
            return -EDOM;
        }
        uint64_t us = tv.sec > 0xffffffffL ? 0 : (uint64_t)tv.sec * 1000000UL + (uint64_t)tv.usec;
        *(opt == SO_RCVTIMEO ? &s->rcvtimeo : &s->sndtimeo) = us;
        return 0;
    }
    if (level == SOL_SOCKET && (opt == SO_BINDTODEVICE || opt == SO_ATTACH_FILTER)) {
        return 0; // One interface besides lo, and no filtering: everything passes
    }
    int32_t val = 0;
    if (len < sizeof(val)) {
        return -EINVAL;
    }
    if (!from_user(&val, val_va, sizeof(val))) {
        return -EFAULT;
    }
    if (level == IPPROTO_TCP) {
        s->nodelay = val != 0;
        return 0;
    }
    if (is_stored_option(opt)) {
        s->bool_opts = val ? s->bool_opts | 1U << opt : s->bool_opts & ~(1U << opt);
        return 0;
    }
    switch (opt) {
    case SO_SNDBUF:
    case SO_RCVBUF:
        // Linux doubles the requested size to account for its overhead.
        val = val < 0 || val > SOCKET_BUF_MAX / 2 ? SOCKET_BUF_MAX : val * 2;
        *(opt == SO_SNDBUF ? &s->sndbuf : &s->rcvbuf) = val > SOCKET_BUF_MIN ? val : SOCKET_BUF_MIN;
        return 0;
    case SO_PASSCRED:
        if (s->domain != AF_UNIX) {
            return -EOPNOTSUPP;
        }
        s->passcred = val != 0;
        return 0;
    case SO_LINGER:
        if (len < sizeof(s->linger)) {
            return -EINVAL;
        }
        return from_user(s->linger, val_va, sizeof(s->linger)) ? 0 : -EFAULT;
    default:
        return -ENOPROTOOPT;
    }
}

long sys_getsockopt(int fd, int level, int opt, vaddr_t val_va, vaddr_t len_va)
{
    struct file *f;
    struct socket *s;
    int err = get_socket_cap(fd, CAP_SOCKOPT, &f, &s);
    if (err != 0) {
        return err;
    }
    int32_t room = 0;
    if (!from_user(&room, len_va, sizeof(room))) {
        return -EFAULT;
    }
    if (room < 0) {
        return -EINVAL;
    }
    int32_t val = 0;
    struct timeval tv;
    const void *src = &val;
    uint32_t size = sizeof(val);
    if (is_tcp_nodelay(s, level, opt)) {
        val = s->nodelay;
    } else if (level != SOL_SOCKET) {
        return -ENOPROTOOPT;
    } else if (is_stored_option(opt)) {
        val = (s->bool_opts >> opt) & 1;
    } else {
        switch (opt) {
        case SO_TYPE:
            val = s->type;
            break;
        case SO_ERROR:
            val = __atomic_exchange_n(&s->error, 0, __ATOMIC_RELAXED);
            break;
        case SO_ACCEPTCONN:
            val = s->ops->is_listening(s);
            break;
        case SO_DOMAIN:
            val = s->domain;
            break;
        case SO_PROTOCOL:
            val = s->protocol;
            break;
        case SO_SNDBUF:
            val = s->sndbuf;
            break;
        case SO_RCVBUF:
            val = s->rcvbuf;
            break;
        case SO_PASSCRED:
            val = s->passcred;
            break;
        case SO_LINGER:
            src = s->linger;
            size = sizeof(s->linger);
            break;
        case SO_PEERCRED:
            src = &s->peer_cred;
            size = sizeof(s->peer_cred);
            break;
        case SO_RCVTIMEO:
        case SO_SNDTIMEO: {
            uint64_t us = opt == SO_RCVTIMEO ? s->rcvtimeo : s->sndtimeo;
            tv = (struct timeval){.sec = (int64_t)(us / 1000000UL), .usec = (int64_t)(us % 1000000UL)};
            src = &tv;
            size = sizeof(tv);
            break;
        }
        default:
            return -ENOPROTOOPT;
        }
    }
    size = size < (uint32_t)room ? size : (uint32_t)room;
    return to_user(val_va, src, size) && to_user(len_va, &size, sizeof(size)) ? 0 : -EFAULT;
}
