// FILE: kernel/net/net.c
// Lightweight Ethernet/ARP/IPv4/ICMP/UDP/TCP stack over VirtIO-net and loopback

#include "net.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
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

#define NET_MAX_SOCKETS     32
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

    // External TCP sequence numbers
    uint32_t tcp_seq;
    uint32_t tcp_ack;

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
static struct spinlock net_lock = SPINLOCK_INIT("net");
static uint16_t next_ephemeral_port = 49152;
static uint64_t next_sock_ino = 0x100000UL;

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
    struct net_socket snap;

    spin_lock(&net_lock);
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_socket *s = &sockets[i];
        if (!s->in_use || s->type != SOCK_STREAM || s->is_loopback) {
            continue;
        }
        if (s->local_port == dst_port && s->peer_ip == src_ip_h && s->peer_port == src_port) {
            if (s->state == SOCK_ST_SYN_SENT && (th->flags & TCP_FLAG_RST)) {
                s->state = SOCK_ST_CLOSED;
            } else if (s->state == SOCK_ST_SYN_SENT && (th->flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == (TCP_FLAG_SYN | TCP_FLAG_ACK)) {
                s->tcp_seq++;
                s->tcp_ack = seq + 1;
                s->state = SOCK_ST_ESTABLISHED;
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
    spin_unlock(&net_lock);

    if (need_ack) {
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

static ssize_t sock_vnode_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    return net_socket_recvfrom(vn, buf, len, NULL, (flags & O_NONBLOCK) ? MSG_DONTWAIT : 0);
}

static ssize_t sock_vnode_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)offset;
    return net_socket_sendto(vn, buf, len, NULL, (flags & O_NONBLOCK) ? MSG_DONTWAIT : 0);
}

static void sock_vnode_release(struct vnode *vn)
{
    int idx = (int)(uintptr_t)vn->priv;
    bool send_fin = false;
    struct net_socket snap;

    spin_lock(&net_lock);
    if (idx >= 0 && idx < NET_MAX_SOCKETS && sockets[idx].in_use) {
        struct net_socket *s = &sockets[idx];
        if (s->type == SOCK_STREAM && s->state == SOCK_ST_ESTABLISHED) {
            if (s->is_loopback && s->peer_idx >= 0 && s->peer_idx < NET_MAX_SOCKETS) {
                struct net_socket *peer = &sockets[s->peer_idx];
                if (peer->in_use && peer->peer_idx == idx) {
                    peer->peer_closed = true;
                    peer->peer_idx = -1;
                    proc_wakeup_io(peer);
                }
            } else if (!s->is_loopback && !s->tx_closed) {
                snap = *s;
                send_fin = true;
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
    spin_unlock(&net_lock);

    if (send_fin) {
        send_tcp_segment(&snap, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    }
    kfree(vn);
}

static short sock_vnode_poll(struct vnode *vn, int flags, short events);

static const struct vnode_ops net_socket_ops = {
    .read = sock_vnode_read,
    .write = sock_vnode_write,
    .release = sock_vnode_release,
    .poll = sock_vnode_poll,
};

static struct vnode *make_socket_vnode(int idx)
{
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    vnode_init(vn, S_IFSOCK | 0777);
    vn->dev = DEV_SOCKET;
    vn->ino = next_sock_ino++;
    vn->nlink = 1;
    vn->ops = &net_socket_ops;
    vn->priv = (void *)(uintptr_t)idx;
    return vn;
}

struct vnode *net_socket_create(int domain, int type, int protocol, int *out_err)
{
    (void)protocol;
    if (domain != AF_INET) {
        if (out_err) *out_err = -EAFNOSUPPORT;
        return NULL;
    }
    int base_type = type & SOCK_TYPE_MASK;
    if (base_type != SOCK_STREAM && base_type != SOCK_DGRAM) {
        if (out_err) *out_err = -EINVAL;
        return NULL;
    }

    spin_lock(&net_lock);
    int idx = alloc_socket_locked(base_type);
    spin_unlock(&net_lock);
    if (idx < 0) {
        if (out_err) *out_err = -ENFILE;
        return NULL;
    }
    return make_socket_vnode(idx);
}

static struct net_socket *get_sock(struct vnode *vn, int *out_idx)
{
    if (!vn || vn->type != VNODE_SOCKET) {
        return NULL;
    }
    int idx = (int)(uintptr_t)vn->priv;
    if (idx < 0 || idx >= NET_MAX_SOCKETS || !sockets[idx].in_use) {
        return NULL;
    }
    if (out_idx) {
        *out_idx = idx;
    }
    return &sockets[idx];
}

int net_socket_bind(struct vnode *vn, const struct sockaddr_in *addr)
{
    if (!addr || addr->sin_family != AF_INET) {
        return -EINVAL;
    }
    uint32_t ip_h = ntohl(addr->sin_addr);
    uint16_t port = ntohs(addr->sin_port);

    spin_lock(&net_lock);
    int idx = -1;
    struct net_socket *s = get_sock(vn, &idx);
    if (!s) {
        spin_unlock(&net_lock);
        return -ENOTSOCK;
    }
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

int net_socket_listen(struct vnode *vn, int backlog)
{
    (void)backlog;
    spin_lock(&net_lock);
    struct net_socket *s = get_sock(vn, NULL);
    if (!s || s->type != SOCK_STREAM) {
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

struct vnode *net_socket_accept(struct vnode *vn, struct sockaddr_in *out_peer, bool nonblock,
                                int *out_err)
{
    spin_lock(&net_lock);
    for (;;) {
        struct net_socket *s = get_sock(vn, NULL);
        if (!s || s->type != SOCK_STREAM || s->state != SOCK_ST_LISTENING) {
            spin_unlock(&net_lock);
            if (out_err) *out_err = -EINVAL;
            return NULL;
        }
        if (s->accept_count > 0) {
            int child_idx = s->accept_q[s->accept_head];
            s->accept_head = (s->accept_head + 1) % NET_ACCEPT_QUEUE;
            s->accept_count--;
            if (out_peer) {
                memset(out_peer, 0, sizeof(*out_peer));
                out_peer->sin_family = AF_INET;
                out_peer->sin_port = htons(sockets[child_idx].peer_port);
                out_peer->sin_addr = htonl(sockets[child_idx].peer_ip);
            }
            spin_unlock(&net_lock);
            return make_socket_vnode(child_idx);
        }
        if (nonblock || proc_sleep(s, &net_lock, 0, true) != 0) {
            spin_unlock(&net_lock);
            if (out_err) *out_err = nonblock ? -EAGAIN : -ERESTARTSYS;
            return NULL;
        }
    }
}

int net_socket_connect(struct vnode *vn, const struct sockaddr_in *addr)
{
    if (!addr || addr->sin_family != AF_INET) {
        return -EINVAL;
    }
    uint32_t dst_ip_h = ntohl(addr->sin_addr);
    uint16_t dst_port = ntohs(addr->sin_port);

    spin_lock(&net_lock);
    int idx = -1;
    struct net_socket *s = get_sock(vn, &idx);
    if (!s) {
        spin_unlock(&net_lock);
        return -ENOTSOCK;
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
    struct net_socket snap = *s;
    spin_unlock(&net_lock);

    send_tcp_segment(&snap, TCP_FLAG_SYN, NULL, 0);

    uint64_t deadline = monotonic_ns() + 2000 * NSEC_PER_MSEC;
    int err = 0;
    spin_lock(&net_lock);
    s = &sockets[idx];
    while (s->state == SOCK_ST_SYN_SENT && err == 0) {
        err = net_wait_locked(s, deadline);
    }
    if (s->state == SOCK_ST_ESTABLISHED) {
        err = 0;
    } else if (s->state == SOCK_ST_CLOSED) {
        err = -ECONNREFUSED;
    }
    spin_unlock(&net_lock);
    return err;
}

ssize_t net_socket_sendto(struct vnode *vn, const void *buf, size_t len,
                          const struct sockaddr_in *dest_addr, int flags)
{
    spin_lock(&net_lock);
    int idx = -1;
    struct net_socket *s = get_sock(vn, &idx);
    if (!s) {
        spin_unlock(&net_lock);
        return -ENOTSOCK;
    }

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

        if (len > NET_UDP_MAX_PAYLOAD) {
            len = NET_UDP_MAX_PAYLOAD;
        }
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
                    if (flags & MSG_DONTWAIT) {
                        err = -EAGAIN;
                    } else if (proc_sleep(peer, &net_lock, 0, true) != 0) {
                        err = -ERESTARTSYS;
                    }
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

ssize_t net_socket_recvfrom(struct vnode *vn, void *buf, size_t len,
                            struct sockaddr_in *out_src, int flags)
{
    if (len == 0) {
        return 0;
    }
    bool peek = (flags & MSG_PEEK) != 0;

    spin_lock(&net_lock);
    for (;;) {
        struct net_socket *s = get_sock(vn, NULL);
        if (!s) {
            spin_unlock(&net_lock);
            return -ENOTSOCK;
        }

        if (s->type == SOCK_DGRAM) {
            if (s->udp_count > 0 && s->udp_q) {
                struct udp_dgram *dg = &s->udp_q[s->udp_head];
                size_t copy_len = (dg->len < len) ? dg->len : len;
                memcpy(buf, dg->data, copy_len);
                if (out_src) {
                    memset(out_src, 0, sizeof(*out_src));
                    out_src->sin_family = AF_INET;
                    out_src->sin_port = htons(dg->src_port);
                    out_src->sin_addr = htonl(dg->src_ip);
                }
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
                if (out_src) {
                    memset(out_src, 0, sizeof(*out_src));
                    out_src->sin_family = AF_INET;
                    out_src->sin_port = htons(s->peer_port);
                    out_src->sin_addr = htonl(s->peer_ip);
                }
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
        bool nonblock = (flags & MSG_DONTWAIT) != 0;
        if (nonblock || proc_sleep(s, &net_lock, 0, true) != 0) {
            spin_unlock(&net_lock);
            return nonblock ? -EAGAIN : -ERESTARTSYS;
        }
    }
}

int net_socket_getsockname(struct vnode *vn, struct sockaddr_in *out_addr)
{
    spin_lock(&net_lock);
    struct net_socket *s = get_sock(vn, NULL);
    if (!s) {
        spin_unlock(&net_lock);
        return -ENOTSOCK;
    }
    memset(out_addr, 0, sizeof(*out_addr));
    out_addr->sin_family = AF_INET;
    out_addr->sin_port = htons(s->local_port);
    out_addr->sin_addr = htonl(s->local_ip);
    spin_unlock(&net_lock);
    return 0;
}

int net_socket_getpeername(struct vnode *vn, struct sockaddr_in *out_addr)
{
    spin_lock(&net_lock);
    struct net_socket *s = get_sock(vn, NULL);
    if (!s || s->state != SOCK_ST_ESTABLISHED) {
        spin_unlock(&net_lock);
        return -ENOTCONN;
    }
    memset(out_addr, 0, sizeof(*out_addr));
    out_addr->sin_family = AF_INET;
    out_addr->sin_port = htons(s->peer_port);
    out_addr->sin_addr = htonl(s->peer_ip);
    spin_unlock(&net_lock);
    return 0;
}

int net_socket_shutdown(struct vnode *vn, int how)
{
    if (how < 0 || how > 2) {
        return -EINVAL;
    }
    spin_lock(&net_lock);
    struct net_socket *s = get_sock(vn, NULL);
    if (!s || s->state != SOCK_ST_ESTABLISHED) {
        spin_unlock(&net_lock);
        return s ? -ENOTCONN : -ENOTSOCK;
    }
    if (how != 1) {
        s->peer_closed = true;
    }
    bool send_fin = how != 0 && !s->tx_closed && s->type == SOCK_STREAM;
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

static short sock_vnode_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    spin_lock(&net_lock);
    struct net_socket *s = get_sock(vn, NULL);
    short revents = 0;
    if (!s) {
        revents = POLLNVAL;
    } else if (s->type == SOCK_DGRAM) {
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
        if (s->state == SOCK_ST_ESTABLISHED &&
            (!s->is_loopback || s->peer_idx < 0 || sockets[s->peer_idx].rx_count < NET_TCP_RX_SIZE)) {
            revents |= POLLOUT;
        }
    }
    spin_unlock(&net_lock);
    return (short)(revents & (events | POLLHUP | POLLERR | POLLNVAL));
}
