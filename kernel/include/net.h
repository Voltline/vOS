// FILE: kernel/include/net.h
// Lightweight Ethernet/ARP/IPv4/ICMP/UDP/TCP stack and POSIX Socket API

#pragma once

#include "common.h"

struct vnode;

// Socket domains & types (Linux ABI)
#define AF_INET      2
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#define SOCK_TYPE_MASK 0xf
#define SOCK_NONBLOCK  04000
#define SOCK_CLOEXEC   02000000

#define MSG_PEEK     0x0002
#define MSG_DONTWAIT 0x0040
#define MSG_NOSIGNAL 0x4000

struct sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;   // network byte order
    uint32_t sin_addr;   // network byte order
    uint8_t  sin_zero[8];
};

void net_init(void);
bool net_poll(void);
void net_handle_irq(void);
bool net_ping_gateway(void);

// Kernel socket operations backing POSIX syscalls
struct vnode *net_socket_create(int domain, int type, int protocol, int *out_err);
int net_socket_bind(struct vnode *vn, const struct sockaddr_in *addr);
int net_socket_listen(struct vnode *vn, int backlog);
struct vnode *net_socket_accept(struct vnode *vn, struct sockaddr_in *out_peer, bool nonblock,
                                int *out_err);
int net_socket_connect(struct vnode *vn, const struct sockaddr_in *addr);
ssize_t net_socket_sendto(struct vnode *vn, const void *buf, size_t len,
                          const struct sockaddr_in *dest_addr, int flags);
ssize_t net_socket_recvfrom(struct vnode *vn, void *buf, size_t len,
                            struct sockaddr_in *out_src, int flags);
int net_socket_getsockname(struct vnode *vn, struct sockaddr_in *out_addr);
int net_socket_getpeername(struct vnode *vn, struct sockaddr_in *out_addr);
int net_socket_shutdown(struct vnode *vn, int how);
short net_socket_poll(struct vnode *vn, short events);
