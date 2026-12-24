// FILE: kernel/include/net.h
// Lightweight Ethernet/ARP/IPv4/ICMP/UDP/TCP stack and POSIX Socket API

#pragma once

#include "common.h"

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
void net_timer_tick(void); // From the timer interrupt: TCP retransmissions and timeouts
uint32_t net_get_loss(void); // Test fault injection: TCP segments dropped per thousand
void net_set_loss(uint32_t permille);
