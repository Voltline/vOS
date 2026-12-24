// FILE: kernel/include/socket.h
// Socket layer shared by the AF_INET and AF_UNIX address families

#pragma once

#include "common.h"
#include "net.h"
#include "smp.h"

struct file;
struct vnode;
struct vnode_ops;

#define AF_UNSPEC      0
#define AF_UNIX        1
#define AF_PACKET      17
#define SOCK_RAW       3
#define SOCK_SEQPACKET 5

#define MSG_CTRUNC       0x0008
#define MSG_TRUNC        0x0020
#define MSG_WAITALL      0x0100
#define MSG_WAITFORONE   0x10000
#define MSG_CMSG_CLOEXEC 0x40000000

#define SHUT_RCV 1
#define SHUT_SND 2

struct sockaddr_un {
    uint16_t sun_family;
    char sun_path[108];
};

struct socket_addr {
    uint32_t len; // 0: no address
    union {
        uint16_t family;
        struct sockaddr_in in;
        struct sockaddr_un un;
        uint8_t raw[128];
    };
};

struct ucred {
    int32_t pid;
    uint32_t uid;
    uint32_t gid;
};

// Everything about a message except its data, which is passed as a kernel buffer.
struct socket_msg {
    int flags;
    int out_flags;
    uint64_t deadline;       // In ticks; 0 waits forever
    struct socket_addr addr; // Destination or source
    bool has_cred;
    struct ucred cred;
    struct file **files; // Descriptors in transit, each with a reference
    int nfiles;
};

struct socket;

struct socket_ops {
    int (*bind)(struct socket *s, const struct socket_addr *addr);
    int (*listen)(struct socket *s, int backlog);
    int (*accept)(struct socket *s, int flags, uint64_t deadline, struct vnode **out);
    int (*connect)(struct socket *s, const struct socket_addr *addr, int flags, uint64_t deadline);
    int (*getname)(struct socket *s, struct socket_addr *addr, bool peer);
    int (*shutdown)(struct socket *s, int how);
    bool (*is_listening)(struct socket *s);
    // send() may accept only part of stream data. A successful send() takes m->files.
    ssize_t (*send)(struct socket *s, const void *buf, size_t len, struct socket_msg *m);
    // recv() returns the bytes stored in `buf`, or the full message size for MSG_TRUNC.
    ssize_t (*recv)(struct socket *s, void *buf, size_t len, struct socket_msg *m);
};

// First member of every socket; vnode->priv points to it.
struct socket {
    const struct socket_ops *ops;
    int domain;
    int type;
    int protocol;
    int error; // Pending SO_ERROR
    bool passcred;
    uint32_t bool_opts; // Options that are only stored: bit N is option N
    bool nodelay;
    int32_t linger[2];
    int sndbuf;
    int rcvbuf;
    uint64_t sndtimeo; // Microseconds, 0 = none
    uint64_t rcvtimeo;
    struct ucred peer_cred;
};

static inline bool socket_reuseaddr(const struct socket *s)
{
    return (s->bool_opts >> 2) & 1; // SO_REUSEADDR
}

void socket_init(struct socket *s, const struct socket_ops *ops, int domain, int type, int protocol);
struct vnode *socket_vnode(struct socket *s, const struct vnode_ops *ops);
// Wait for `chan` as proc_sleep() does. Returns 0, or the error for a system call with `flags`
// and `deadline` to fail with.
int socket_wait(const void *chan, struct spinlock *lk, int flags, uint64_t deadline);
int socket_int_to_user(vaddr_t arg_va, int32_t value); // For ioctl()

// Address families
int net_socket_create(int type, struct vnode **out);
int net_raw_create(int protocol, struct vnode **out);              // AF_INET SOCK_RAW, ioctls only
int net_packet_create(int type, int protocol, struct vnode **out); // AF_PACKET
ssize_t net_proc_show(const char *name, char *buf, size_t max);    // /proc/net/<name>
int unix_socket_create(int type, int protocol, struct vnode **out);
int unix_socket_pair(int type, int protocol, struct vnode *out[2]);

// read()/write() families on a socket
long socket_rw(struct file *f, vaddr_t buf_va, size_t len, bool write);
long socket_rwv(struct file *f, vaddr_t iov_va, int iovcnt, bool write);
long socket_write_kernel(struct file *f, const void *buf, size_t len); // For sendfile()

long sys_socket(int domain, int type, int protocol);
long sys_socketpair(int domain, int type, int protocol, vaddr_t fds_va);
long sys_bind(int fd, vaddr_t addr_va, uint32_t addrlen);
long sys_listen(int fd, int backlog);
long sys_accept(int fd, vaddr_t addr_va, vaddr_t addrlen_va, int flags);
long sys_connect(int fd, vaddr_t addr_va, uint32_t addrlen);
long sys_sendto(int fd, vaddr_t buf_va, size_t len, int flags, vaddr_t dest_va, uint32_t addrlen);
long sys_recvfrom(int fd, vaddr_t buf_va, size_t len, int flags, vaddr_t src_va, vaddr_t addrlen_va);
long sys_sendmsg(int fd, vaddr_t msg_va, int flags);
long sys_recvmsg(int fd, vaddr_t msg_va, int flags);
long sys_sendmmsg(int fd, vaddr_t vec_va, uint32_t vlen, int flags);
long sys_recvmmsg(int fd, vaddr_t vec_va, uint32_t vlen, int flags, vaddr_t timeout_va);
long sys_getsockname(int fd, vaddr_t addr_va, vaddr_t addrlen_va, bool peer);
long sys_setsockopt(int fd, int level, int opt, vaddr_t val_va, uint32_t len);
long sys_getsockopt(int fd, int level, int opt, vaddr_t val_va, vaddr_t len_va);
long sys_shutdown(int fd, int how);
