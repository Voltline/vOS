// FILE: kernel/include/port.h
// Ports: vOS's native message queues (docs/ports.md). user/include/vos/port.h mirrors the ABI.
#pragma once

#include "common.h"

#define PORT_INLINE_MAX (64U * 1024U)
#define PORT_FDS_MAX    16
#define PORT_QUEUE_MAX  64
#define PORT_REGION_MAX (256UL << 20)
#define PORT_SHORT_SIZE 32 // An id and four 64-bit words

// Flags of port_create(), port_send_right(), port_lookup(), port_send(), and port_recv()
#define PORT_NONBLOCK     0x1
#define PORT_CLOEXEC      0x2 // New descriptors close on exec
#define PORT_RECV_CLOEXEC PORT_CLOEXEC

// port_msg.flags
#define PORT_MSG_MOVE       0x1   // Send: unmap the region from the sender
#define PORT_MSG_HAS_REGION 0x100 // Receipt: a region was mapped
#define PORT_MSG_SHORT      0x200 // Receipt: sent by port_send_short()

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
_Static_assert(sizeof(struct port_msg) == 80, "port_msg ABI");

struct file;
struct trap_frame;
bool port_is_receive_right(const struct file *f);
long sys_port(long nr, const uint64_t a[6], struct trap_frame *frame);
size_t port_proc_status(char *buf, size_t len); // /proc/vos/ports

// Posts: a short message that kernel code, an interrupt handler included, sends again and again
// to the port of send right `fd` (docs/drivers.md). Firing queues it once; until it is received,
// later firings OR their bits into word 0 and count in word 1. Received, both start again at 0.
struct port_post;
struct port_post *port_post_new(int fd, uint32_t id, int *err);
void port_post_fire(struct port_post *pp, uint64_t bits); // Interrupt context is fine
void port_post_free(struct port_post *pp);
