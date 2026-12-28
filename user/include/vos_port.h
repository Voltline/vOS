// FILE: user/include/vos_port.h
// Ports: vOS's native message queues (docs/ports.md). Mirrors kernel/include/port.h.

#pragma once

#include <stdint.h>
#include <unistd.h>
#include <sys/syscall.h>

#define SYS_port_create     500
#define SYS_port_send_right 501
#define SYS_port_send       502
#define SYS_port_recv       503
#define SYS_port_call       504
#define SYS_port_send_short 505
#define SYS_port_recv_short 506
#define SYS_port_publish    507
#define SYS_port_lookup     508

#define PORT_INLINE_MAX (64U * 1024U)
#define PORT_FDS_MAX    16
#define PORT_QUEUE_MAX  64

#define PORT_NONBLOCK     0x1
#define PORT_CLOEXEC      0x2
#define PORT_RECV_CLOEXEC PORT_CLOEXEC

#define PORT_MSG_MOVE       0x1
#define PORT_MSG_HAS_REGION 0x100
#define PORT_MSG_SHORT      0x200

struct port_msg {
    uint32_t id;
    uint32_t flags;
    uint64_t data;
    uint32_t size;
    uint32_t capacity;
    uint64_t fds;
    uint32_t nfds;
    uint32_t fd_capacity;
    int32_t reply;
    uint32_t reserved0;
    uint64_t region;
    uint64_t region_len;
    int32_t pid, uid, gid;
    uint32_t reserved1;
};

// A message with no reply right, descriptors, or region
static inline struct port_msg port_msg_init(uint32_t id, void *data, uint32_t size)
{
    struct port_msg m = {0};
    m.id = id;
    m.data = (uint64_t)(uintptr_t)data;
    m.size = size;
    m.capacity = size;
    m.reply = -1;
    return m;
}

static inline int port_create(int flags) { return (int)syscall(SYS_port_create, flags); }
static inline int port_send_right(int recv_fd, int flags) { return (int)syscall(SYS_port_send_right, recv_fd, flags); }
static inline int port_send(int fd, const struct port_msg *m, int flags, uint64_t timeout_ns)
{
    return (int)syscall(SYS_port_send, fd, m, flags, timeout_ns);
}
static inline int port_recv(int fd, struct port_msg *m, int flags, uint64_t timeout_ns)
{
    return (int)syscall(SYS_port_recv, fd, m, flags, timeout_ns);
}
static inline int port_call(int fd, const struct port_msg *req, struct port_msg *reply, uint64_t timeout_ns)
{
    return (int)syscall(SYS_port_call, fd, req, reply, timeout_ns);
}
// A short send waits for room in a full queue unless PORT_NONBLOCK is given, here or on the
// descriptor: the call has no timeout, since every argument register carries a word.
static inline int port_send_short_flags(int fd, uint32_t id, int flags, uint64_t w0, uint64_t w1, uint64_t w2,
                                        uint64_t w3)
{
    uint64_t id_flags = (uint64_t)id | ((uint64_t)(unsigned)flags << 32);
    return (int)syscall(SYS_port_send_short, fd, id_flags, w0, w1, w2, w3);
}

static inline int port_send_short(int fd, uint32_t id, uint64_t w0, uint64_t w1, uint64_t w2, uint64_t w3)
{
    return (int)syscall(SYS_port_send_short, fd, id, w0, w1, w2, w3);
}
static inline int port_publish(int fd, const char *path, unsigned mode)
{
    return (int)syscall(SYS_port_publish, fd, path, mode);
}
static inline int port_lookup(const char *path, int flags) { return (int)syscall(SYS_port_lookup, path, flags); }

// Receive a short message: returns its id (or -1 with errno) and stores its four words in `w`,
// which the kernel leaves in the next four argument registers.
static inline int port_recv_short(int fd, int flags, uint64_t w[4])
{
#if defined(__riscv)
    register long a0 __asm__("a0") = fd;
    register long a1 __asm__("a1") = flags;
    register long a2 __asm__("a2");
    register long a3 __asm__("a3");
    register long a4 __asm__("a4");
    register long a7 __asm__("a7") = SYS_port_recv_short;
    __asm__ volatile("ecall" : "+r"(a0), "+r"(a1), "=r"(a2), "=r"(a3), "=r"(a4) : "r"(a7) : "memory");
#elif defined(__aarch64__)
    register long a0 __asm__("x0") = fd;
    register long a1 __asm__("x1") = flags;
    register long a2 __asm__("x2");
    register long a3 __asm__("x3");
    register long a4 __asm__("x4");
    register long a7 __asm__("x8") = SYS_port_recv_short;
    __asm__ volatile("svc #0" : "+r"(a0), "+r"(a1), "=r"(a2), "=r"(a3), "=r"(a4) : "r"(a7) : "memory");
#else
#error "port_recv_short: unknown architecture"
#endif
    if (a0 < 0 && a0 > -4096) {
        extern int *__errno_location(void);
        *__errno_location() = (int)-a0;
        return -1;
    }
    w[0] = (uint64_t)a1;
    w[1] = (uint64_t)a2;
    w[2] = (uint64_t)a3;
    w[3] = (uint64_t)a4;
    return (int)a0;
}
