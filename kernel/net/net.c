// FILE: kernel/net/net.c
// Lightweight Ethernet/ARP/IPv4/ICMP/UDP/TCP stack over VirtIO-net and loopback

#include "net.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "proc_internal.h"
#include "timer.h"
#include "smp.h"
#include "socket.h"
#include "syscall.h"
#include "trap.h"
#include "vfs.h"
#include "virtio_net.h"

// Default QEMU SLIRP user-net static configuration:
//   Guest IP : 10.0.2.15
//   Netmask  : 255.255.255.0
//   Gateway  : 10.0.2.2
//   Loopback : 127.0.0.1
#define NET_LOCAL_IP   0x0a00020fU // 10.0.2.15 (host byte order)
#define NET_NETMASK    0xffffff00U // 255.255.255.0
#define NET_GATEWAY_IP 0x0a000202U // 10.0.2.2
#define NET_LOOPBACK   0x7f000001U // 127.0.0.1

#define ETH_TYPE_IPV4 0x0800U
#define ETH_TYPE_ARP  0x0806U

#define IP_PROTO_ICMP 1U
#define IP_PROTO_TCP  6U
#define IP_PROTO_UDP  17U

#define ARP_OP_REQ    1U
#define ARP_OP_REPLY  2U

#define ICMP_ECHO_REPLY 0U
#define ICMP_ECHO_REQ   8U

#define TCP_FLAG_FIN 0x01U
#define TCP_FLAG_SYN 0x02U
#define TCP_FLAG_RST 0x04U
#define TCP_FLAG_PSH 0x08U
#define TCP_FLAG_ACK 0x10U

static inline uint16_t bswap16(uint16_t x)
{
    return (uint16_t)((x >> 8) | (x << 8));
}

static inline uint32_t bswap32(uint32_t x)
{
    return ((x & 0x000000ffU) << 24) |
           ((x & 0x0000ff00U) << 8)  |
           ((x & 0x00ff0000U) >> 8)  |
           ((x & 0xff000000U) >> 24);
}

#define htons(x) bswap16(x)
#define ntohs(x) bswap16(x)
#define htonl(x) bswap32(x)
#define ntohl(x) bswap32(x)

struct eth_hdr {
    uint8_t dst[6];
    uint8_t src[6];
    uint16_t ethertype;
} __attribute__((packed));

struct arp_pkt {
    uint16_t htype;
    uint16_t ptype;
    uint8_t hlen;
    uint8_t plen;
    uint16_t oper;
    uint8_t sha[6];
    uint32_t spa;
    uint8_t tha[6];
    uint32_t tpa;
} __attribute__((packed));

struct ipv4_hdr {
    uint8_t ver_ihl;
    uint8_t tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t ttl;
    uint8_t proto;
    uint16_t csum;
    uint32_t src;
    uint32_t dst;
} __attribute__((packed));

struct icmp_hdr {
    uint8_t type;
    uint8_t code;
    uint16_t csum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed));

struct udp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t len;
    uint16_t csum;
} __attribute__((packed));

struct tcp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t data_off;
    uint8_t flags;
    uint16_t window;
    uint16_t csum;
    uint16_t urgent;
} __attribute__((packed));

// ===== ARP Table =====

#define ARP_TABLE_SIZE 16

struct arp_entry {
    bool valid;
    uint32_t ip; // host byte order
    uint8_t mac[6];
};

static struct arp_entry arp_table[ARP_TABLE_SIZE];
static uint8_t local_mac[6];
static uint16_t ip_id_counter = 1;
static volatile bool icmp_echo_got_reply = false;
static volatile uint16_t icmp_echo_expect_seq = 0;

// ===== Socket Table =====

#define NET_MAX_SOCKETS     1024 // 328 bytes each; buffers are allocated on use
#define NET_TCP_RX_SIZE     8192
#define NET_UDP_QUEUE_MAX   16
#define NET_UDP_MAX_PAYLOAD 1472
#define NET_ACCEPT_QUEUE    8

enum sock_state {
    SOCK_ST_FREE = 0,
    SOCK_ST_UNBOUND,
    SOCK_ST_BOUND,
    SOCK_ST_LISTENING,
    SOCK_ST_SYN_SENT,
    SOCK_ST_SYN_RCVD, // Passive open: our SYN|ACK awaits the peer's ACK
    SOCK_ST_ESTABLISHED,
    SOCK_ST_CLOSED,
};

struct udp_dgram {
    uint32_t src_ip;   // host byte order
    uint16_t src_port; // host byte order
    uint16_t len;
    uint8_t data[NET_UDP_MAX_PAYLOAD];
};

struct net_socket {
    struct socket base;
    bool in_use;
    int type; // SOCK_STREAM or SOCK_DGRAM
    enum sock_state state;
    bool is_loopback;
    bool peer_closed; // Peer will send no more data
    bool tx_closed;   // Local side shut down for writing

    uint32_t local_ip;   // host byte order (0 = INADDR_ANY)
    uint16_t local_port; // host byte order
    uint32_t peer_ip;    // host byte order
    uint16_t peer_port;  // host byte order

    // Loopback TCP direct peer index (-1 if none / external)
    int peer_idx;
    // Passive open in progress: the listening socket that gets the connection
    int listener_idx;

    // External TCP sequence numbers
    uint32_t tcp_seq;
    uint32_t tcp_ack;

    // Active open in progress: the SYN is sent again after `syn_resend` until `syn_expires`.
    // `syn_timer` wakes waiters so that they do that.
    uint64_t syn_resend, syn_expires;
    uint64_t syn_backoff;
    struct ktimer syn_timer;
    bool connect_failed; // A later connect() may try again

    // TCP stream RX ring buffer
    uint8_t *rx_buf;
    size_t rx_head;
    size_t rx_tail;
    size_t rx_count;

    // TCP accept queue (socket indices)
    int accept_q[NET_ACCEPT_QUEUE];
    int accept_head;
    int accept_tail;
    int accept_count;

    // UDP datagram queue (lazily allocated)
    struct udp_dgram *udp_q;
    int udp_head;
    int udp_tail;
    int udp_count;
};

static struct net_socket sockets[NET_MAX_SOCKETS];
static const struct socket_ops net_ops;
static struct spinlock net_lock = SPINLOCK_INIT("net");
static uint16_t next_ephemeral_port = 49152;

static uint16_t inet_checksum(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = 0;
    while (len > 1) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += (uint32_t)p[0] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffU) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

static uint16_t tcp_udp_checksum(uint32_t src_ip_h, uint32_t dst_ip_h, uint8_t proto,
                                 const void *seg, size_t seg_len)
{
    uint32_t sum = 0;
    sum += (src_ip_h >> 16) & 0xffffU;
    sum += src_ip_h & 0xffffU;
    sum += (dst_ip_h >> 16) & 0xffffU;
    sum += dst_ip_h & 0xffffU;
    sum += proto;
    sum += (uint32_t)seg_len;

    const uint8_t *p = (const uint8_t *)seg;
    size_t len = seg_len;
    while (len > 1) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += (uint32_t)p[0] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffU) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

static bool is_local_ip(uint32_t ip_h)
{
    return ip_h == NET_LOOPBACK || ip_h == NET_LOCAL_IP || ip_h == 0 ||
           ((ip_h & 0xff000000U) == 0x7f000000U);
}

static void arp_update_locked(uint32_t ip_h, const uint8_t mac[6])
{
    proc_wakeup(arp_table);
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip_h) {
            memcpy(arp_table[i].mac, mac, 6);
            return;
        }
    }
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (!arp_table[i].valid) {
            arp_table[i].valid = true;
            arp_table[i].ip = ip_h;
            memcpy(arp_table[i].mac, mac, 6);
            return;
        }
    }
    arp_table[0].valid = true;
    arp_table[0].ip = ip_h;
    memcpy(arp_table[0].mac, mac, 6);
}

static bool arp_lookup_locked(uint32_t ip_h, uint8_t out_mac[6])
{
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip_h) {
            memcpy(out_mac, arp_table[i].mac, 6);
            return true;
        }
    }
    return false;
}

static void send_arp_request(uint32_t target_ip_h)
{
    uint8_t frame[sizeof(struct eth_hdr) + sizeof(struct arp_pkt)];
    struct eth_hdr *eth = (struct eth_hdr *)frame;
    struct arp_pkt *arp = (struct arp_pkt *)(frame + sizeof(struct eth_hdr));

    memset(eth->dst, 0xff, 6);
    memcpy(eth->src, local_mac, 6);
    eth->ethertype = htons(ETH_TYPE_ARP);

    arp->htype = htons(1);
    arp->ptype = htons(ETH_TYPE_IPV4);
    arp->hlen = 6;
    arp->plen = 4;
    arp->oper = htons(ARP_OP_REQ);
    memcpy(arp->sha, local_mac, 6);
    arp->spa = htonl(NET_LOCAL_IP);
    memset(arp->tha, 0, 6);
    arp->tpa = htonl(target_ip_h);

    virtio_net_send(frame, sizeof(frame));
}

static void send_arp_reply(const uint8_t dst_mac[6], uint32_t dst_ip_h)
{
    uint8_t frame[sizeof(struct eth_hdr) + sizeof(struct arp_pkt)];
    struct eth_hdr *eth = (struct eth_hdr *)frame;
    struct arp_pkt *arp = (struct arp_pkt *)(frame + sizeof(struct eth_hdr));

    memcpy(eth->dst, dst_mac, 6);
    memcpy(eth->src, local_mac, 6);
    eth->ethertype = htons(ETH_TYPE_ARP);

    arp->htype = htons(1);
    arp->ptype = htons(ETH_TYPE_IPV4);
    arp->hlen = 6;
    arp->plen = 4;
    arp->oper = htons(ARP_OP_REPLY);
    memcpy(arp->sha, local_mac, 6);
    arp->spa = htonl(NET_LOCAL_IP);
    memcpy(arp->tha, dst_mac, 6);
    arp->tpa = htonl(dst_ip_h);

    virtio_net_send(frame, sizeof(frame));
}

// Wait for `chan` to change with net_lock held. Boot code has no process to put to sleep and
// polls the device instead.
static int net_wait_locked(const void *chan, uint64_t deadline)
{
    if (proc_current()->pid == 0) {
        spin_unlock(&net_lock);
        net_poll();
        spin_lock(&net_lock);
        return monotonic_ns() >= deadline ? -ETIMEDOUT : 0;
    }
    return proc_sleep(chan, &net_lock, deadline, true);
}

static void syn_timer_fire(struct ktimer *t, uint64_t count)
{
    (void)count;
    sched_wakeup_io_locked(t->arg);
}

// Finish an active open with net_lock held: `err` is 0 or why it failed.
static void connect_done_locked(struct net_socket *s, int err)
{
    spin_lock(&proc_lock);
    timer_cancel_locked(&s->syn_timer);
    spin_unlock(&proc_lock);
    s->state = err == 0 ? SOCK_ST_ESTABLISHED : SOCK_ST_CLOSED;
    s->connect_failed = err != 0;
    if (err != 0) {
        s->base.error = err;
    }
    proc_wakeup_io(s);
}

// Time out an active open, or tell whether to send the SYN again. Needs net_lock.
static bool connect_check_locked(struct net_socket *s)
{
    if (s->state != SOCK_ST_SYN_SENT) {
        return false;
    }
    uint64_t now = monotonic_ns();
    if (now >= s->syn_expires) {
        connect_done_locked(s, ETIMEDOUT);
        return false;
    }
    if (now < s->syn_resend) {
        return false;
    }
    s->syn_backoff *= 2;
    s->syn_resend = now + s->syn_backoff;
    return true;
}

static void send_tcp_segment(struct net_socket *s, uint8_t flags, const void *data, size_t len);
static void drop_socket_locked(struct net_socket *s);
static int alloc_socket_locked(int type);

static uint32_t next_hop_ip(uint32_t dst_ip_h)
{
    return ((dst_ip_h & NET_NETMASK) == (NET_LOCAL_IP & NET_NETMASK)) ? dst_ip_h : NET_GATEWAY_IP;
}

static bool resolve_next_hop_mac(uint32_t dst_ip_h, uint8_t out_mac[6])
{
    uint32_t next_hop = next_hop_ip(dst_ip_h);

    spin_lock(&net_lock);
    bool found = arp_lookup_locked(next_hop, out_mac);
    spin_unlock(&net_lock);
    if (found) {
        return true;
    }

    // Interrupt handlers cannot wait for a reply. Their peers are normally known already
    // (see net_poll), and a lost ACK is recovered by the sender's retransmission.
    if (smp_cpu()->in_irq) {
        send_arp_request(next_hop);
        return false;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        send_arp_request(next_hop);
        uint64_t deadline = monotonic_ns() + 200 * NSEC_PER_MSEC;
        spin_lock(&net_lock);
        int err = 0;
        while (!(found = arp_lookup_locked(next_hop, out_mac)) && err == 0) {
            err = net_wait_locked(arp_table, deadline);
        }
        spin_unlock(&net_lock);
        if (found) {
            return true;
        }
        if (err == -EINTR) {
            break;
        }
    }
    return false;
}

static int send_ipv4_packet(uint32_t dst_ip_h, uint8_t proto, const void *payload, size_t len)
{
    if (!virtio_net_ready() || len + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) > VIRTIO_NET_MTU) {
        return -1;
    }

    uint8_t dst_mac[6];
    if (!resolve_next_hop_mac(dst_ip_h, dst_mac)) {
        return -1;
    }

    uint8_t frame[VIRTIO_NET_MTU];
    struct eth_hdr *eth = (struct eth_hdr *)frame;
    struct ipv4_hdr *ip = (struct ipv4_hdr *)(frame + sizeof(struct eth_hdr));

    memcpy(eth->dst, dst_mac, 6);
    memcpy(eth->src, local_mac, 6);
    eth->ethertype = htons(ETH_TYPE_IPV4);

    ip->ver_ihl = 0x45;
    ip->tos = 0;
    ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + len));
    ip->id = htons(ip_id_counter++);
    ip->frag_off = 0;
    ip->ttl = 64;
    ip->proto = proto;
    ip->csum = 0;
    ip->src = htonl(NET_LOCAL_IP);
    ip->dst = htonl(dst_ip_h);
    ip->csum = htons(inet_checksum(ip, sizeof(struct ipv4_hdr)));

    memcpy(frame + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), payload, len);
    return virtio_net_send(frame, sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + len);
}

static void send_tcp_segment(struct net_socket *s, uint8_t flags, const void *data, size_t len)
{
    uint8_t seg[sizeof(struct tcp_hdr) + 1400];
    if (len > 1400) {
        len = 1400;
    }
    struct tcp_hdr *tcp = (struct tcp_hdr *)seg;
    tcp->src_port = htons(s->local_port);
    tcp->dst_port = htons(s->peer_port);
    tcp->seq = htonl(s->tcp_seq);
    tcp->ack = htonl(s->tcp_ack);
    tcp->data_off = (uint8_t)((sizeof(struct tcp_hdr) / 4) << 4);
    tcp->flags = flags;
    tcp->window = htons((uint16_t)(NET_TCP_RX_SIZE - s->rx_count));
    tcp->csum = 0;
    tcp->urgent = 0;
    if (len > 0 && data) {
        memcpy(seg + sizeof(struct tcp_hdr), data, len);
    }
    size_t seg_len = sizeof(struct tcp_hdr) + len;
    tcp->csum = htons(tcp_udp_checksum(NET_LOCAL_IP, s->peer_ip, IP_PROTO_TCP, seg, seg_len));
    send_ipv4_packet(s->peer_ip, IP_PROTO_TCP, seg, seg_len);
}

// Queue received stream data. Returns how much fit; the caller must not acknowledge the rest.
static size_t tcp_rx_push_locked(struct net_socket *s, const uint8_t *data, size_t len)
{
    if (!s->rx_buf) {
        s->rx_buf = (uint8_t *)kmalloc(NET_TCP_RX_SIZE);
    }
    size_t space = NET_TCP_RX_SIZE - s->rx_count;
    size_t n = len < space ? len : space;
    for (size_t i = 0; i < n; i++) {
        s->rx_buf[s->rx_tail] = data[i];
        s->rx_tail = (s->rx_tail + 1) % NET_TCP_RX_SIZE;
    }
    s->rx_count += n;
    proc_wakeup_io(s);
    return n;
}

static void handle_arp_packet(const uint8_t *pkt, size_t len)
{
    if (len < sizeof(struct arp_pkt)) {
        return;
    }
    const struct arp_pkt *arp = (const struct arp_pkt *)pkt;
    if (ntohs(arp->htype) != 1 || ntohs(arp->ptype) != ETH_TYPE_IPV4) {
        return;
    }
    uint32_t spa = ntohl(arp->spa);
    uint32_t tpa = ntohl(arp->tpa);

    spin_lock(&net_lock);
    arp_update_locked(spa, arp->sha);
    spin_unlock(&net_lock);

    if (ntohs(arp->oper) == ARP_OP_REQ && tpa == NET_LOCAL_IP) {
        send_arp_reply(arp->sha, spa);
    }
}

static void handle_icmp_packet(uint32_t src_ip_h, const uint8_t *pkt, size_t len)
{
    if (len < sizeof(struct icmp_hdr)) {
        return;
    }
    const struct icmp_hdr *icmp = (const struct icmp_hdr *)pkt;
    if (icmp->type == ICMP_ECHO_REPLY) {
        if (ntohs(icmp->seq) == icmp_echo_expect_seq) {
            icmp_echo_got_reply = true;
        }
    } else if (icmp->type == ICMP_ECHO_REQ && len <= 1400) {
        uint8_t reply[1400];
        memcpy(reply, pkt, len);
        struct icmp_hdr *rh = (struct icmp_hdr *)reply;
        rh->type = ICMP_ECHO_REPLY;
        rh->csum = 0;
        rh->csum = htons(inet_checksum(reply, len));
        send_ipv4_packet(src_ip_h, IP_PROTO_ICMP, reply, len);
    }
}

static void deliver_udp_locked(uint32_t src_ip_h, uint16_t src_port,
                               uint32_t dst_ip_h, uint16_t dst_port,
                               const uint8_t *data, size_t len)
{
    (void)dst_ip_h;
    if (len > NET_UDP_MAX_PAYLOAD) {
        len = NET_UDP_MAX_PAYLOAD;
    }
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_socket *s = &sockets[i];
        if (!s->in_use || s->type != SOCK_DGRAM || s->local_port != dst_port) {
            continue;
        }
        if (!s->udp_q) {
            s->udp_q = (struct udp_dgram *)kzalloc(sizeof(struct udp_dgram) * NET_UDP_QUEUE_MAX);
        }
        if (s->udp_count < NET_UDP_QUEUE_MAX) {
            struct udp_dgram *dg = &s->udp_q[s->udp_tail];
            dg->src_ip = src_ip_h;
            dg->src_port = src_port;
            dg->len = (uint16_t)len;
            memcpy(dg->data, data, len);
            s->udp_tail = (s->udp_tail + 1) % NET_UDP_QUEUE_MAX;
            s->udp_count++;
            proc_wakeup_io(s);
        }
        return;
    }
}

static void handle_udp_packet(uint32_t src_ip_h, uint32_t dst_ip_h, const uint8_t *pkt, size_t len)
{
    if (len < sizeof(struct udp_hdr)) {
        return;
    }
    const struct udp_hdr *uh = (const struct udp_hdr *)pkt;
    uint16_t src_port = ntohs(uh->src_port);
    uint16_t dst_port = ntohs(uh->dst_port);
    uint16_t ulen = ntohs(uh->len);
    if (ulen < sizeof(struct udp_hdr) || ulen > len) {
        return;
    }
    spin_lock(&net_lock);
    deliver_udp_locked(src_ip_h, src_port, dst_ip_h, dst_port,
                       pkt + sizeof(struct udp_hdr), ulen - sizeof(struct udp_hdr));
    spin_unlock(&net_lock);
}

// A SYN for a listening socket: answer with SYN|ACK from a new socket, which waits for the
// peer's ACK in SYN_RCVD. Too many pending connections, and the SYN is ignored: the peer sends
// it again.
static void passive_open_locked(uint32_t src_ip, uint16_t src_port, uint16_t dst_port, uint32_t seq,
                                struct net_socket *snap, uint8_t *reply)
{
    int listener = -1;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        const struct net_socket *s = &sockets[i];
        if (s->in_use && s->type == SOCK_STREAM && s->state == SOCK_ST_LISTENING && s->local_port == dst_port &&
            (s->local_ip == 0 || s->local_ip == NET_LOCAL_IP)) {
            listener = i;
            break;
        }
    }
    if (listener < 0) {
        memset(snap, 0, sizeof(*snap)); // Connection refused
        snap->local_port = dst_port;
        snap->peer_ip = src_ip;
        snap->peer_port = src_port;
        snap->tcp_ack = seq + 1;
        *reply = TCP_FLAG_RST | TCP_FLAG_ACK;
        return;
    }
    int pending = sockets[listener].accept_count;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        pending += sockets[i].in_use && sockets[i].state == SOCK_ST_SYN_RCVD && sockets[i].listener_idx == listener;
    }
    int idx = pending < NET_ACCEPT_QUEUE ? alloc_socket_locked(SOCK_STREAM) : -1;
    if (idx < 0) {
        return;
    }
    struct net_socket *c = &sockets[idx];
    c->state = SOCK_ST_SYN_RCVD;
    c->listener_idx = listener;
    c->local_ip = NET_LOCAL_IP;
    c->local_port = dst_port;
    c->peer_ip = src_ip;
    c->peer_port = src_port;
    c->tcp_ack = seq + 1;
    c->tcp_seq = 0x20000000U + (uint32_t)(timer_ticks() * 131U) + (uint32_t)idx * 7919U;
    *snap = *c;
    c->tcp_seq++; // The SYN takes one sequence number
    *reply = TCP_FLAG_SYN | TCP_FLAG_ACK;
}

// A segment for a socket in SYN_RCVD. Returns true once the handshake is complete and the
// connection waits in the listener's accept queue.
static bool passive_open_step_locked(struct net_socket *s, const struct tcp_hdr *th, struct net_socket *snap,
                                     uint8_t *reply)
{
    if (th->flags & TCP_FLAG_RST) {
        drop_socket_locked(s);
        return false;
    }
    if (th->flags & TCP_FLAG_SYN) { // Our SYN|ACK was lost; send it again
        *snap = *s;
        snap->tcp_seq--;
        *reply = TCP_FLAG_SYN | TCP_FLAG_ACK;
        return false;
    }
    if (!(th->flags & TCP_FLAG_ACK) || ntohl(th->ack) != s->tcp_seq) {
        return false;
    }
    struct net_socket *l = &sockets[s->listener_idx];
    if (!l->in_use || l->state != SOCK_ST_LISTENING || l->local_port != s->local_port ||
        l->accept_count >= NET_ACCEPT_QUEUE) {
        drop_socket_locked(s);
        return false;
    }
    s->state = SOCK_ST_ESTABLISHED;
    l->accept_q[l->accept_tail] = (int)(s - sockets);
    l->accept_tail = (l->accept_tail + 1) % NET_ACCEPT_QUEUE;
    l->accept_count++;
    proc_wakeup_io(l);
    return true;
}

static void handle_tcp_packet(uint32_t src_ip_h, const uint8_t *pkt, size_t len)
{
    if (len < sizeof(struct tcp_hdr)) {
        return;
    }
    const struct tcp_hdr *th = (const struct tcp_hdr *)pkt;
    size_t hdr_len = (size_t)((th->data_off >> 4) & 0xf) * 4;
    if (hdr_len < sizeof(struct tcp_hdr) || hdr_len > len) {
        return;
    }
    uint16_t src_port = ntohs(th->src_port);
    uint16_t dst_port = ntohs(th->dst_port);
    uint32_t seq = ntohl(th->seq);
    const uint8_t *payload = pkt + hdr_len;
    size_t payload_len = len - hdr_len;

    bool need_ack = false;
    uint8_t reply = 0; // Flags of a reply other than a plain ACK
    struct net_socket snap;

    spin_lock(&net_lock);
    bool matched = false;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_socket *s = &sockets[i];
        if (!s->in_use || s->type != SOCK_STREAM || s->is_loopback || s->state == SOCK_ST_LISTENING) {
            continue;
        }
        if (s->local_port == dst_port && s->peer_ip == src_ip_h && s->peer_port == src_port) {
            matched = true;
            if (s->state == SOCK_ST_SYN_RCVD) {
                if (!passive_open_step_locked(s, th, &snap, &reply)) {
                    break; // Still in the handshake, or dropped
                }
                // Established; the ACK may carry data, handled below
            }
            if (s->state == SOCK_ST_SYN_SENT && (th->flags & TCP_FLAG_RST)) {
                connect_done_locked(s, ECONNREFUSED);
            } else if (s->state == SOCK_ST_SYN_SENT && (th->flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == (TCP_FLAG_SYN | TCP_FLAG_ACK)) {
                s->tcp_seq++;
                s->tcp_ack = seq + 1;
                connect_done_locked(s, 0);
                snap = *s;
                need_ack = true;
            } else if (s->state == SOCK_ST_ESTABLISHED) {
                bool fin = (th->flags & TCP_FLAG_FIN) != 0;
                if (payload_len > 0 || fin) {
                    // Accept in-order data only; duplicates, gaps, and data beyond the
                    // window are answered with the current ACK so the peer retransmits.
                    if (seq == s->tcp_ack && !s->peer_closed) {
                        size_t n = payload_len ? tcp_rx_push_locked(s, payload, payload_len) : 0;
                        s->tcp_ack += (uint32_t)n;
                        if (fin && n == payload_len) {
                            s->tcp_ack++;
                            s->peer_closed = true;
                        }
                    }
                    snap = *s;
                    need_ack = true;
                }
                if (th->flags & TCP_FLAG_RST) {
                    s->peer_closed = true;
                    s->state = SOCK_ST_CLOSED;
                }
            }
            proc_wakeup_io(s);
            break;
        }
    }
    if (!matched && (th->flags & (TCP_FLAG_SYN | TCP_FLAG_ACK | TCP_FLAG_RST)) == TCP_FLAG_SYN) {
        passive_open_locked(src_ip_h, src_port, dst_port, seq, &snap, &reply);
    } else if (!matched && !(th->flags & TCP_FLAG_RST)) {
        // Nothing here has this connection: tell the peer, as RFC 793 asks.
        memset(&snap, 0, sizeof(snap));
        snap.local_port = dst_port;
        snap.peer_ip = src_ip_h;
        snap.peer_port = src_port;
        if (th->flags & TCP_FLAG_ACK) {
            snap.tcp_seq = ntohl(th->ack);
            reply = TCP_FLAG_RST;
        } else {
            snap.tcp_ack = seq + (uint32_t)payload_len + ((th->flags & TCP_FLAG_SYN) ? 1 : 0);
            reply = TCP_FLAG_RST | TCP_FLAG_ACK;
        }
    }
    spin_unlock(&net_lock);

    if (reply) {
        send_tcp_segment(&snap, reply, NULL, 0);
    } else if (need_ack) {
        send_tcp_segment(&snap, TCP_FLAG_ACK, NULL, 0);
    }
}

// Process a batch of received frames. Returns false once the device queue is empty.
bool net_poll(void)
{
    if (!virtio_net_ready()) {
        return false;
    }
    uint8_t frame[VIRTIO_NET_MTU];
    for (int budget = 0; budget < 8; budget++) {
        int n = virtio_net_recv(frame, sizeof(frame));
        if (n < (int)sizeof(struct eth_hdr)) {
            return false;
        }
        const struct eth_hdr *eth = (const struct eth_hdr *)frame;
        uint16_t etype = ntohs(eth->ethertype);
        const uint8_t *payload = frame + sizeof(struct eth_hdr);
        size_t plen = (size_t)n - sizeof(struct eth_hdr);

        if (etype == ETH_TYPE_ARP) {
            handle_arp_packet(payload, plen);
        } else if (etype == ETH_TYPE_IPV4 && plen >= sizeof(struct ipv4_hdr)) {
            const struct ipv4_hdr *ip = (const struct ipv4_hdr *)payload;
            size_t ihl = (size_t)(ip->ver_ihl & 0x0f) * 4;
            uint16_t total = ntohs(ip->total_len);
            if (ihl < sizeof(struct ipv4_hdr) || total < ihl || total > plen) {
                continue;
            }
            uint32_t src_ip = ntohl(ip->src);
            uint32_t dst_ip = ntohl(ip->dst);
            if (dst_ip != NET_LOCAL_IP && dst_ip != 0xffffffffU) {
                continue;
            }
            // Learn the sender's MAC so that replies never need an ARP round trip.
            spin_lock(&net_lock);
            arp_update_locked(next_hop_ip(src_ip), eth->src);
            spin_unlock(&net_lock);
            const uint8_t *l4 = payload + ihl;
            size_t l4_len = (size_t)total - ihl;
            if (ip->proto == IP_PROTO_ICMP) {
                handle_icmp_packet(src_ip, l4, l4_len);
            } else if (ip->proto == IP_PROTO_UDP) {
                handle_udp_packet(src_ip, dst_ip, l4, l4_len);
            } else if (ip->proto == IP_PROTO_TCP) {
                handle_tcp_packet(src_ip, l4, l4_len);
            }
        }
    }
    return true;
}

void net_handle_irq(void)
{
    // Acknowledge first: frames arriving during the drain raise a new interrupt.
    virtio_net_ack_irq();
    while (net_poll()) {
    }
}

bool net_ping_gateway(void)
{
    if (!virtio_net_ready()) {
        return false;
    }

    uint8_t pkt[sizeof(struct icmp_hdr) + 8];
    struct icmp_hdr *icmp = (struct icmp_hdr *)pkt;
    icmp->type = ICMP_ECHO_REQ;
    icmp->code = 0;
    icmp->csum = 0;
    icmp->id = htons(0x764f);
    icmp->seq = htons(1);
    memcpy(pkt + sizeof(struct icmp_hdr), "vOS-PING", 8);
    icmp->csum = htons(inet_checksum(pkt, sizeof(pkt)));

    icmp_echo_got_reply = false;
    icmp_echo_expect_seq = 1;

    if (send_ipv4_packet(NET_GATEWAY_IP, IP_PROTO_ICMP, pkt, sizeof(pkt)) < 0) {
        return false;
    }

    uint64_t start = timer_ticks();
    while (timer_ticks() - start < 50) {
        net_poll();
        if (icmp_echo_got_reply) {
            return true;
        }
    }
    return false;
}

void net_init(void)
{
    memset(sockets, 0, sizeof(sockets));
    memset(arp_table, 0, sizeof(arp_table));
    spin_init(&net_lock, "net");

    if (virtio_net_init()) {
        virtio_net_get_mac(local_mac);
        printf("[INIT] VirtIO-net ready: mac=%x:%x:%x:%x:%x:%x ip=10.0.2.15 gw=10.0.2.2\n",
               local_mac[0], local_mac[1], local_mac[2],
               local_mac[3], local_mac[4], local_mac[5]);
    } else {
        printf("[INIT] VirtIO-net not attached (loopback-only networking active)\n");
    }
}

// ===== VFS Socket Operations =====

static int alloc_socket_locked(int type)
{
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        if (!sockets[i].in_use) {
            struct net_socket *s = &sockets[i];
            memset(s, 0, sizeof(*s));
            socket_init(&s->base, &net_ops, AF_INET, type, type == SOCK_STREAM ? IP_PROTO_TCP : IP_PROTO_UDP);
            s->in_use = true;
            s->type = type;
            s->state = SOCK_ST_UNBOUND;
            s->peer_idx = -1;
            return i;
        }
    }
    return -1;
}

static uint16_t alloc_ephemeral_port_locked(void)
{
    for (int tries = 0; tries < 1024; tries++) {
        uint16_t port = next_ephemeral_port++;
        if (next_ephemeral_port < 49152) {
            next_ephemeral_port = 49152;
        }
        bool used = false;
        for (int i = 0; i < NET_MAX_SOCKETS; i++) {
            if (sockets[i].in_use && sockets[i].local_port == port) {
                used = true;
                break;
            }
        }
        if (!used) {
            return port;
        }
    }
    return 50000;
}

// Frees a socket slot. A loopback peer sees the end of the stream.
static void drop_socket_locked(struct net_socket *s)
{
    int idx = (int)(s - sockets);
    if (s->is_loopback && s->peer_idx >= 0 && s->peer_idx < NET_MAX_SOCKETS) {
        struct net_socket *peer = &sockets[s->peer_idx];
        if (peer->in_use && peer->peer_idx == idx) {
            peer->peer_closed = true;
            peer->peer_idx = -1;
            proc_wakeup_io(peer);
        }
    }
    if (s->rx_buf) {
        kfree(s->rx_buf);
    }
    if (s->udp_q) {
        kfree(s->udp_q);
    }
    memset(s, 0, sizeof(*s));
    s->peer_idx = -1;
}

// Connections that a closing listener never accepted, finished or still in the handshake, go
// with it. Their peers are not told; they time out.
static void drop_unaccepted_locked(struct net_socket *listener)
{
    int idx = (int)(listener - sockets);
    for (; listener->accept_count > 0; listener->accept_count--) {
        drop_socket_locked(&sockets[listener->accept_q[listener->accept_head]]);
        listener->accept_head = (listener->accept_head + 1) % NET_ACCEPT_QUEUE;
    }
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        if (sockets[i].in_use && sockets[i].state == SOCK_ST_SYN_RCVD && sockets[i].listener_idx == idx) {
            drop_socket_locked(&sockets[i]);
        }
    }
}

static void sock_vnode_release(struct vnode *vn)
{
    int idx = (int)((struct net_socket *)vn->priv - sockets);
    bool send_fin = false;
    struct net_socket snap;

    spin_lock(&net_lock);
    if (idx >= 0 && idx < NET_MAX_SOCKETS && sockets[idx].in_use) {
        struct net_socket *s = &sockets[idx];
        spin_lock(&proc_lock);
        timer_cancel_locked(&s->syn_timer);
        spin_unlock(&proc_lock);
        if (s->type == SOCK_STREAM && s->state == SOCK_ST_ESTABLISHED && !s->is_loopback && !s->tx_closed) {
            snap = *s;
            send_fin = true;
        } else if (s->state == SOCK_ST_LISTENING) {
            drop_unaccepted_locked(s);
        }
        drop_socket_locked(s);
    }
    spin_unlock(&net_lock);

    if (send_fin) {
        send_tcp_segment(&snap, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    }
    kfree(vn);
}

static short sock_vnode_poll(struct vnode *vn, int flags, short events);
static int sock_vnode_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va);

static const struct vnode_ops net_socket_ops = {
    .release = sock_vnode_release,
    .poll = sock_vnode_poll,
    .ioctl = sock_vnode_ioctl,
};

int net_socket_create(int type, struct vnode **out)
{
    if (type != SOCK_STREAM && type != SOCK_DGRAM) {
        return -EINVAL;
    }
    spin_lock(&net_lock);
    int idx = alloc_socket_locked(type);
    spin_unlock(&net_lock);
    if (idx < 0) {
        return -ENFILE;
    }
    *out = socket_vnode(&sockets[idx].base, &net_socket_ops);
    return 0;
}

static void set_addr(struct socket_addr *out, uint32_t ip_h, uint16_t port)
{
    memset(out, 0, sizeof(*out));
    out->len = sizeof(out->in);
    out->in.sin_family = AF_INET;
    out->in.sin_port = htons(port);
    out->in.sin_addr = htonl(ip_h);
}

static int net_bind(struct socket *so, const struct socket_addr *addr)
{
    if (addr->len < sizeof(addr->in) || addr->family != AF_INET) {
        return -EINVAL;
    }
    uint32_t ip_h = ntohl(addr->in.sin_addr);
    uint16_t port = ntohs(addr->in.sin_port);

    spin_lock(&net_lock);
    struct net_socket *s = (struct net_socket *)so;
    int idx = (int)(s - sockets);
    if (port == 0) {
        port = alloc_ephemeral_port_locked();
    } else {
        for (int i = 0; i < NET_MAX_SOCKETS; i++) {
            if (i != idx && sockets[i].in_use && sockets[i].type == s->type &&
                sockets[i].local_port == port && sockets[i].state != SOCK_ST_ESTABLISHED) {
                spin_unlock(&net_lock);
                return -EADDRINUSE;
            }
        }
    }
    s->local_ip = ip_h;
    s->local_port = port;
    s->state = SOCK_ST_BOUND;
    spin_unlock(&net_lock);
    return 0;
}

static int net_listen(struct socket *so, int backlog)
{
    (void)backlog;
    spin_lock(&net_lock);
    struct net_socket *s = (struct net_socket *)so;
    if (s->type != SOCK_STREAM) {
        spin_unlock(&net_lock);
        return -EOPNOTSUPP;
    }
    if (s->local_port == 0) {
        s->local_port = alloc_ephemeral_port_locked();
    }
    s->state = SOCK_ST_LISTENING;
    spin_unlock(&net_lock);
    return 0;
}

static bool net_is_listening(struct socket *so)
{
    return ((struct net_socket *)so)->state == SOCK_ST_LISTENING;
}

static int net_accept(struct socket *so, int flags, uint64_t deadline, struct vnode **out)
{
    struct net_socket *s = (struct net_socket *)so;
    int child_idx = -1;
    int err = 0;
    spin_lock(&net_lock);
    while (err == 0 && child_idx < 0) {
        if (s->type != SOCK_STREAM) {
            err = -EOPNOTSUPP;
        } else if (s->state != SOCK_ST_LISTENING) {
            err = -EINVAL;
        } else if (s->accept_count > 0) {
            child_idx = s->accept_q[s->accept_head];
            s->accept_head = (s->accept_head + 1) % NET_ACCEPT_QUEUE;
            s->accept_count--;
        } else {
            err = socket_wait(s, &net_lock, flags, deadline);
        }
    }
    spin_unlock(&net_lock);
    if (err == 0) {
        *out = socket_vnode(&sockets[child_idx].base, &net_socket_ops);
    }
    return err;
}

// Wait for an active open to finish. Returns 0 or a negative error.
static int connect_wait(struct net_socket *s, int flags, uint64_t deadline)
{
    if (flags & MSG_DONTWAIT) {
        return -EINPROGRESS;
    }
    int err = 0;
    spin_lock(&net_lock);
    while (s->state == SOCK_ST_SYN_SENT && err == 0) {
        uint64_t until = deadline && deadline < s->syn_resend ? deadline : s->syn_resend;
        err = net_wait_locked(s, until);
        if (err == -ETIMEDOUT && deadline && monotonic_ns() >= deadline) {
            err = -EINPROGRESS; // SO_SNDTIMEO ran out; the connection goes on
        } else if (err == -ETIMEDOUT || err == 0) {
            err = 0;
            if (connect_check_locked(s)) {
                struct net_socket snap = *s;
                spin_unlock(&net_lock);
                send_tcp_segment(&snap, TCP_FLAG_SYN, NULL, 0);
                spin_lock(&net_lock);
            }
        } else {
            err = -EINTR; // Not restarted: a restarted call would find the connection in progress
        }
    }
    if (err == 0 && s->state != SOCK_ST_ESTABLISHED) {
        err = -__atomic_exchange_n(&s->base.error, 0, __ATOMIC_RELAXED);
        err = err ? err : -ECONNREFUSED;
    }
    spin_unlock(&net_lock);
    return err;
}

static int net_connect(struct socket *so, const struct socket_addr *addr, int flags, uint64_t deadline)
{
    if (addr->len < sizeof(addr->family)) {
        return -EINVAL;
    }
    if (addr->family != AF_INET) {
        return -EAFNOSUPPORT;
    }
    if (addr->len < sizeof(addr->in)) {
        return -EINVAL;
    }
    uint32_t dst_ip_h = ntohl(addr->in.sin_addr);
    uint16_t dst_port = ntohs(addr->in.sin_port);

    spin_lock(&net_lock);
    struct net_socket *s = (struct net_socket *)so;
    int idx = (int)(s - sockets);
    if (s->type == SOCK_STREAM) {
        int err = s->state == SOCK_ST_SYN_SENT    ? -EALREADY
                  : s->state == SOCK_ST_LISTENING ? -EINVAL
                  : s->state == SOCK_ST_ESTABLISHED || (s->state == SOCK_ST_CLOSED && !s->connect_failed)
                      ? -EISCONN
                      : 0;
        if (err != 0) {
            spin_unlock(&net_lock);
            return err;
        }
        s->connect_failed = false;
        s->peer_closed = false;
    }
    if (s->local_port == 0) {
        s->local_port = alloc_ephemeral_port_locked();
    }
    s->peer_ip = dst_ip_h;
    s->peer_port = dst_port;

    if (s->type == SOCK_DGRAM) {
        s->state = SOCK_ST_ESTABLISHED;
        spin_unlock(&net_lock);
        return 0;
    }

    // Loopback / local TCP connect
    if (is_local_ip(dst_ip_h)) {
        int srv_idx = -1;
        for (int i = 0; i < NET_MAX_SOCKETS; i++) {
            if (sockets[i].in_use && sockets[i].type == SOCK_STREAM &&
                sockets[i].state == SOCK_ST_LISTENING &&
                sockets[i].local_port == dst_port) {
                srv_idx = i;
                break;
            }
        }
        if (srv_idx < 0) {
            spin_unlock(&net_lock);
            return -ECONNREFUSED;
        }
        struct net_socket *srv = &sockets[srv_idx];
        if (srv->accept_count >= NET_ACCEPT_QUEUE) {
            spin_unlock(&net_lock);
            return -ECONNREFUSED;
        }
        int child_idx = alloc_socket_locked(SOCK_STREAM);
        if (child_idx < 0) {
            spin_unlock(&net_lock);
            return -ENOMEM;
        }
        struct net_socket *child = &sockets[child_idx];
        child->state = SOCK_ST_ESTABLISHED;
        child->is_loopback = true;
        child->local_ip = dst_ip_h ? dst_ip_h : NET_LOOPBACK;
        child->local_port = dst_port;
        child->peer_ip = NET_LOOPBACK;
        child->peer_port = s->local_port;
        child->peer_idx = idx;

        s->state = SOCK_ST_ESTABLISHED;
        s->is_loopback = true;
        s->local_ip = NET_LOOPBACK;
        s->peer_ip = child->local_ip;
        s->peer_idx = child_idx;

        srv->accept_q[srv->accept_tail] = child_idx;
        srv->accept_tail = (srv->accept_tail + 1) % NET_ACCEPT_QUEUE;
        srv->accept_count++;
        proc_wakeup_io(srv);

        spin_unlock(&net_lock);
        return 0;
    }

    // External TCP active open via VirtIO-net
    s->is_loopback = false;
    s->local_ip = NET_LOCAL_IP;
    s->tcp_seq = 0x10000000U + (uint32_t)(timer_ticks() * 131U);
    s->tcp_ack = 0;
    s->state = SOCK_ST_SYN_SENT;
    uint64_t now = monotonic_ns();
    s->syn_backoff = 1000 * NSEC_PER_MSEC;
    s->syn_resend = now + s->syn_backoff;
    s->syn_expires = now + 20000 * NSEC_PER_MSEC;
    s->syn_timer.fire = syn_timer_fire;
    s->syn_timer.arg = s;
    spin_lock(&proc_lock);
    timer_set_locked(&s->syn_timer, CLOCK_MONOTONIC, false, s->syn_backoff, 500 * NSEC_PER_MSEC);
    spin_unlock(&proc_lock);
    struct net_socket snap = *s;
    spin_unlock(&net_lock);

    send_tcp_segment(&snap, TCP_FLAG_SYN, NULL, 0);
    return connect_wait(s, flags, deadline);
}

static ssize_t net_send(struct socket *so, const void *buf, size_t len, struct socket_msg *m)
{
    struct net_socket *s = (struct net_socket *)so;
    const struct sockaddr_in *dest_addr = m->addr.len ? &m->addr.in : NULL;
    if (dest_addr && (m->addr.len < sizeof(*dest_addr) || dest_addr->sin_family != AF_INET)) {
        return -EINVAL;
    }
    if (s->type == SOCK_DGRAM && len > NET_UDP_MAX_PAYLOAD) {
        return -EMSGSIZE;
    }
    spin_lock(&net_lock);

    if (s->type == SOCK_DGRAM) {
        uint32_t dst_ip = dest_addr ? ntohl(dest_addr->sin_addr) : s->peer_ip;
        uint16_t dst_port = dest_addr ? ntohs(dest_addr->sin_port) : s->peer_port;
        if (dst_port == 0) {
            spin_unlock(&net_lock);
            return -EDESTADDRREQ;
        }
        if (s->local_port == 0) {
            s->local_port = alloc_ephemeral_port_locked();
        }
        uint16_t src_port = s->local_port;

        if (is_local_ip(dst_ip)) {
            deliver_udp_locked(NET_LOOPBACK, src_port, dst_ip, dst_port,
                               (const uint8_t *)buf, len);
            spin_unlock(&net_lock);
            return (ssize_t)len;
        }
        spin_unlock(&net_lock);

        uint8_t udp_buf[sizeof(struct udp_hdr) + NET_UDP_MAX_PAYLOAD];
        struct udp_hdr *uh = (struct udp_hdr *)udp_buf;
        uh->src_port = htons(src_port);
        uh->dst_port = htons(dst_port);
        uh->len = htons((uint16_t)(sizeof(struct udp_hdr) + len));
        uh->csum = 0;
        memcpy(udp_buf + sizeof(struct udp_hdr), buf, len);
        uh->csum = htons(tcp_udp_checksum(NET_LOCAL_IP, dst_ip, IP_PROTO_UDP,
                                          udp_buf, sizeof(struct udp_hdr) + len));
        if (send_ipv4_packet(dst_ip, IP_PROTO_UDP, udp_buf, sizeof(struct udp_hdr) + len) < 0) {
            return -EIO;
        }
        return (ssize_t)len;
    }

    // SOCK_STREAM
    if (s->tx_closed) {
        spin_unlock(&net_lock);
        return -EPIPE;
    }
    if (s->state != SOCK_ST_ESTABLISHED) {
        spin_unlock(&net_lock);
        return -ENOTCONN;
    }
    if (s->is_loopback) {
        size_t sent = 0;
        while (sent < len) {
            ssize_t err = 0;
            if (s->peer_idx < 0) {
                err = -EPIPE;
            } else {
                struct net_socket *peer = &sockets[s->peer_idx];
                sent += tcp_rx_push_locked(peer, (const uint8_t *)buf + sent, len - sent);
                if (sent < len) {
                    err = socket_wait(peer, &net_lock, m->flags, m->deadline);
                }
            }
            if (err != 0) {
                spin_unlock(&net_lock);
                return sent > 0 ? (ssize_t)sent : err;
            }
        }
        spin_unlock(&net_lock);
        return (ssize_t)sent;
    }

    size_t sent = 0;
    while (sent < len) {
        size_t chunk = (len - sent > 1400) ? 1400 : (len - sent);
        struct net_socket snap = *s;
        s->tcp_seq += (uint32_t)chunk;
        spin_unlock(&net_lock);
        send_tcp_segment(&snap, TCP_FLAG_PSH | TCP_FLAG_ACK, (const uint8_t *)buf + sent, chunk);
        sent += chunk;
        spin_lock(&net_lock);
    }
    spin_unlock(&net_lock);
    return (ssize_t)sent;
}

static ssize_t net_recv(struct socket *so, void *buf, size_t len, struct socket_msg *m)
{
    struct net_socket *s = (struct net_socket *)so;
    bool peek = (m->flags & MSG_PEEK) != 0;

    spin_lock(&net_lock);
    for (;;) {
        if (s->type == SOCK_DGRAM) {
            if (s->udp_count > 0 && s->udp_q) {
                struct udp_dgram *dg = &s->udp_q[s->udp_head];
                size_t copy_len = (dg->len < len) ? dg->len : len;
                memcpy(buf, dg->data, copy_len);
                if (copy_len < dg->len) {
                    m->out_flags |= MSG_TRUNC;
                    copy_len = (m->flags & MSG_TRUNC) ? dg->len : copy_len;
                }
                set_addr(&m->addr, dg->src_ip, dg->src_port);
                if (!peek) {
                    s->udp_head = (s->udp_head + 1) % NET_UDP_QUEUE_MAX;
                    s->udp_count--;
                }
                spin_unlock(&net_lock);
                return (ssize_t)copy_len;
            }
        } else {
            if (s->rx_count > 0 && s->rx_buf) {
                size_t copy_len = (s->rx_count < len) ? s->rx_count : len;
                uint8_t *out = (uint8_t *)buf;
                for (size_t i = 0; i < copy_len; i++) {
                    out[i] = s->rx_buf[(s->rx_head + i) % NET_TCP_RX_SIZE];
                }
                bool window_was_full = s->rx_count > NET_TCP_RX_SIZE / 2;
                if (!peek) {
                    s->rx_head = (s->rx_head + copy_len) % NET_TCP_RX_SIZE;
                    s->rx_count -= copy_len;
                    proc_wakeup_io(s); // A loopback peer may be waiting for space
                }
                set_addr(&m->addr, s->peer_ip, s->peer_port);
                struct net_socket snap = *s;
                spin_unlock(&net_lock);
                if (!snap.is_loopback && window_was_full && !peek) {
                    send_tcp_segment(&snap, TCP_FLAG_ACK, NULL, 0); // Reopen the window
                }
                return (ssize_t)copy_len;
            }
            if (s->state != SOCK_ST_ESTABLISHED && s->state != SOCK_ST_CLOSED) {
                spin_unlock(&net_lock);
                return -ENOTCONN;
            }
            if (s->peer_closed || s->state == SOCK_ST_CLOSED) {
                spin_unlock(&net_lock);
                return 0; // EOF
            }
        }
        int err = socket_wait(s, &net_lock, m->flags, m->deadline);
        if (err != 0) {
            spin_unlock(&net_lock);
            return err;
        }
    }
}

static int net_getname(struct socket *so, struct socket_addr *addr, bool peer)
{
    struct net_socket *s = (struct net_socket *)so;
    spin_lock(&net_lock);
    int err = peer && s->state != SOCK_ST_ESTABLISHED ? -ENOTCONN : 0;
    if (err == 0) {
        set_addr(addr, peer ? s->peer_ip : s->local_ip, peer ? s->peer_port : s->local_port);
    }
    spin_unlock(&net_lock);
    return err;
}

static int net_shutdown(struct socket *so, int how)
{
    struct net_socket *s = (struct net_socket *)so;
    spin_lock(&net_lock);
    if (s->state != SOCK_ST_ESTABLISHED) {
        spin_unlock(&net_lock);
        return -ENOTCONN;
    }
    if (how & SHUT_RCV) {
        s->peer_closed = true;
    }
    bool send_fin = (how & SHUT_SND) && !s->tx_closed && s->type == SOCK_STREAM;
    struct net_socket snap = *s;
    if (send_fin) {
        s->tx_closed = true;
        if (s->is_loopback && s->peer_idx >= 0) {
            sockets[s->peer_idx].peer_closed = true;
            proc_wakeup_io(&sockets[s->peer_idx]);
        }
        s->tcp_seq++;
    }
    proc_wakeup_io(s);
    spin_unlock(&net_lock);
    if (send_fin && !snap.is_loopback) {
        send_tcp_segment(&snap, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    }
    return 0;
}

static const struct socket_ops net_ops = {
    .bind = net_bind,
    .listen = net_listen,
    .accept = net_accept,
    .connect = net_connect,
    .getname = net_getname,
    .shutdown = net_shutdown,
    .is_listening = net_is_listening,
    .send = net_send,
    .recv = net_recv,
};

static int sock_vnode_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    if (req != FIONREAD) {
        return -ENOTTY;
    }
    struct net_socket *s = (struct net_socket *)vn->priv;
    spin_lock(&net_lock);
    size_t n = s->type == SOCK_STREAM ? s->rx_count : s->udp_count > 0 ? s->udp_q[s->udp_head].len : 0;
    spin_unlock(&net_lock);
    return socket_int_to_user(arg_va, (int32_t)n);
}

static short sock_vnode_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    spin_lock(&net_lock);
    struct net_socket *s = (struct net_socket *)vn->priv;
    if (connect_check_locked(s)) {
        struct net_socket snap = *s;
        spin_unlock(&net_lock);
        send_tcp_segment(&snap, TCP_FLAG_SYN, NULL, 0);
        spin_lock(&net_lock);
    }
    short revents = s->base.error ? POLLERR : 0;
    if (s->type == SOCK_DGRAM) {
        revents = (short)((s->udp_count > 0 ? POLLIN : 0) | POLLOUT);
    } else if (s->state == SOCK_ST_LISTENING) {
        revents = s->accept_count > 0 ? POLLIN : 0;
    } else {
        if (s->rx_count > 0 || s->peer_closed || s->state == SOCK_ST_CLOSED) {
            revents |= POLLIN;
        }
        if (s->state == SOCK_ST_CLOSED || (s->peer_closed && s->tx_closed)) {
            revents |= POLLHUP;
        }
        if (s->connect_failed) {
            revents |= POLLOUT; // Writable so that a non-blocking connect() learns the result
        }
        if (s->state == SOCK_ST_ESTABLISHED &&
            (!s->is_loopback || s->peer_idx < 0 || sockets[s->peer_idx].rx_count < NET_TCP_RX_SIZE)) {
            revents |= POLLOUT;
        }
    }
    spin_unlock(&net_lock);
    return (short)(revents & (events | POLLHUP | POLLERR));
}
