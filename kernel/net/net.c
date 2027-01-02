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
#include "trace.h"

// Default QEMU SLIRP user-net static configuration:
//   Guest IP : 10.0.2.15
//   Netmask  : 255.255.255.0
//   Gateway  : 10.0.2.2
//   Loopback : 127.0.0.1
// Interface configuration (host byte order). ifconfig, route, and DHCP change it.
static uint32_t net_ip = 0x0a00020fU;      // 10.0.2.15
static uint32_t net_mask = 0xffffff00U;    // 255.255.255.0
static uint32_t net_gateway = 0x0a000202U; // 10.0.2.2; 0 = no default route
#define NET_LOCAL_IP   net_ip
#define NET_NETMASK    net_mask
#define NET_GATEWAY_IP net_gateway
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

static uint64_t eth_rx_packets, eth_rx_bytes, eth_tx_packets, eth_tx_bytes;
static bool eth_up = true;

static int net_xmit(const void *frame, size_t len)
{
    __atomic_fetch_add(&eth_tx_packets, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&eth_tx_bytes, len, __ATOMIC_RELAXED);
    TRACE(TRACE_NET_TX, len, 0, 0);
    return virtio_net_send(frame, len);
}

static uint16_t ip_id_counter = 1;
static volatile bool icmp_echo_got_reply = false;
static volatile uint16_t icmp_echo_expect_seq = 0;

// ===== Socket Table =====

#define NET_MAX_SOCKETS     1024 // 328 bytes each; buffers are allocated on use
#define NET_TCP_RX_SIZE     65536
#define NET_UDP_MAX_PAYLOAD 65507 // An IPv4 datagram's limit; above the MTU it goes in fragments
#define NET_ACCEPT_MAX      128
#define NET_SYN_MAX         64   // Half-open connections a listener keeps; a new SYN ages out the oldest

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

// TCP connection states, numbered as /proc/net/tcp shows them
enum tcp_state {
    TCP_ESTABLISHED = 1,
    TCP_SYN_SENT,
    TCP_SYN_RECV,
    TCP_FIN_WAIT1,
    TCP_FIN_WAIT2,
    TCP_TIME_WAIT,
    TCP_CLOSE,
    TCP_CLOSE_WAIT,
    TCP_LAST_ACK,
    TCP_LISTEN,
    TCP_CLOSING,
};

// A segment received ahead of a gap
struct ooo_seg {
    struct ooo_seg *next;
    uint32_t seq;
    uint32_t len;
    bool fin;
    uint8_t data[];
};

// Control block of an external TCP connection
struct tcb {
    enum tcp_state st;
    uint32_t iss;
    uint32_t snd_una, snd_nxt, snd_max; // snd_max: the highest sequence number sent
    uint32_t snd_wnd, snd_wl1, snd_wl2;
    uint8_t snd_wscale, rcv_wscale;
    bool wscale_ok;
    uint32_t mss;
    uint32_t cwnd, ssthresh, recover;
    bool in_recovery;
    int dupacks;
    uint64_t srtt, rttvar, rto; // Nanoseconds
    bool have_rtt;
    bool timing; // An RTT measurement of rtt_seq is running
    uint32_t rtt_seq;
    uint64_t rtt_start;
    int retries;
    uint64_t rtx_at;   // Retransmission or window probe, 0 = none
    uint64_t close_at; // End of TIME_WAIT, or of an orphan's FIN_WAIT_2
    // Unacknowledged and unsent data: s_len bytes from sequence number sbuf_seq, at s_head
    uint8_t *sbuf;
    uint32_t s_head, s_len, sbuf_seq;
    bool fin_queued; // A FIN follows the data
    uint32_t rcv_nxt;
    struct ooo_seg *ooo;
    uint32_t ooo_bytes;
    bool ack_now; // An ACK is owed
};

struct udp_dgram {
    struct udp_dgram *next;
    uint32_t src_ip;   // host byte order
    uint16_t src_port; // host byte order
    uint16_t len;
    uint8_t data[];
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

    struct tcb *tcb;     // External TCP connections
    bool orphan;         // Closed by the application; the connection finishes on its own
    bool connect_failed; // A later connect() may try again
    uint64_t order;      // When it joined a queue: a half-open passive connection (SYN_RCVD), or a
                         // non-blocking loopback connect() waiting for room in a backlog (SYN_SENT)

    // TCP stream RX ring buffer
    uint8_t *rx_buf;
    size_t rx_head;
    size_t rx_tail;
    size_t rx_count;

    // TCP accept queue (socket indices, dynamically allocated on listen())
    int *accept_q;
    int accept_cap;
    int accept_backlog;
    int accept_head;
    int accept_tail;
    int accept_count;

    // UDP datagram queue (byte-bounded linked list, respects SO_RCVBUF)
    struct udp_dgram *udp_head;
    struct udp_dgram *udp_tail;
    size_t udp_bytes;
    int udp_count;
};

static struct net_socket sockets[NET_MAX_SOCKETS];
static int net_high_water = 0; // One past the highest in-use socket index
static uint64_t order_next; // The last net_socket.order given
static const struct socket_ops net_ops;
static struct spinlock net_lock = SPINLOCK_INIT("net");
static uint16_t next_ephemeral_port = 49152;

static uint64_t sum_be_bytes(uint64_t sum, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len >= 8) {
        uint64_t v = ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
                     ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
                     ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
                     ((uint64_t)p[6] << 8)  | (uint64_t)p[7];
        sum += (v >> 48) & 0xffffU;
        sum += (v >> 32) & 0xffffU;
        sum += (v >> 16) & 0xffffU;
        sum += v & 0xffffU;
        p += 8;
        len -= 8;
    }
    while (len > 1) {
        sum += ((uint64_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += (uint64_t)p[0] << 8;
    }
    return sum;
}

static uint16_t fold_checksum(uint64_t sum)
{
    while (sum >> 16) {
        sum = (sum & 0xffffU) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

static uint16_t inet_checksum(const void *data, size_t len)
{
    return fold_checksum(sum_be_bytes(0, data, len));
}

static uint16_t tcp_udp_checksum(uint32_t src_ip_h, uint32_t dst_ip_h, uint8_t proto,
                                 const void *seg, size_t seg_len)
{
    uint64_t sum = 0;
    sum += (src_ip_h >> 16) & 0xffffU;
    sum += src_ip_h & 0xffffU;
    sum += (dst_ip_h >> 16) & 0xffffU;
    sum += dst_ip_h & 0xffffU;
    sum += proto;
    sum += (uint64_t)seg_len;
    return fold_checksum(sum_be_bytes(sum, seg, seg_len));
}

static bool is_local_ip(uint32_t ip_h)
{
    return ip_h == NET_LOOPBACK || ip_h == NET_LOCAL_IP || ip_h == 0 ||
           ((ip_h & 0xff000000U) == 0x7f000000U);
}

// Whether a listener bound to its address takes a local connect() to `dst_ip_h`: one bound to
// 127.0.0.1 is not reachable through the guest's own address, as on Linux.
static bool listener_takes(const struct net_socket *l, uint32_t dst_ip_h)
{
    return l->local_ip == 0 || l->local_ip == dst_ip_h || (dst_ip_h == 0 && l->local_ip == NET_LOOPBACK);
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

    net_xmit(frame, sizeof(frame));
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

    net_xmit(frame, sizeof(frame));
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

static void drop_socket_locked(struct net_socket *s);
static int alloc_socket_locked(int type);
struct packet_socket;
static struct packet_socket *packet_sockets;
static void packet_deliver_locked(const struct eth_hdr *eth, const uint8_t *payload, size_t len);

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

#define IP_MF          0x2000 // More fragments
#define IP_OFFSET_MASK 0x1fff // In 8-byte units
#define IP_FRAG_PAYLOAD ((VIRTIO_NET_MTU - sizeof(struct eth_hdr) - sizeof(struct ipv4_hdr)) & ~7UL)

// Send `payload` to `dst_ip_h`, in fragments when it does not fit one frame (RFC 791).
static int send_ipv4_packet(uint32_t dst_ip_h, uint8_t proto, const void *payload, size_t len)
{
    if (!virtio_net_ready() || len > 0xffffU - sizeof(struct ipv4_hdr)) {
        return -1;
    }

    uint8_t dst_mac[6];
    if (dst_ip_h == 0xffffffffU) {
        memset(dst_mac, 0xff, 6); // Limited broadcast, e.g. DHCP
    } else if (!resolve_next_hop_mac(dst_ip_h, dst_mac)) {
        return -1;
    }

    uint8_t frame[VIRTIO_NET_MTU];
    struct eth_hdr *eth = (struct eth_hdr *)frame;
    struct ipv4_hdr *ip = (struct ipv4_hdr *)(frame + sizeof(struct eth_hdr));

    memcpy(eth->dst, dst_mac, 6);
    memcpy(eth->src, local_mac, 6);
    eth->ethertype = htons(ETH_TYPE_IPV4);

    uint16_t id = ip_id_counter++;
    size_t off = 0;
    do {
        size_t part = len - off > IP_FRAG_PAYLOAD ? IP_FRAG_PAYLOAD : len - off;
        bool more = off + part < len;
        ip->ver_ihl = 0x45;
        ip->tos = 0;
        ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + part));
        ip->id = htons(id);
        ip->frag_off = htons((uint16_t)((more ? IP_MF : 0) | (off / 8)));
        ip->ttl = 64;
        ip->proto = proto;
        ip->csum = 0;
        ip->src = htonl(NET_LOCAL_IP);
        ip->dst = htonl(dst_ip_h);
        ip->csum = htons(inet_checksum(ip, sizeof(struct ipv4_hdr)));
        memcpy(frame + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), (const uint8_t *)payload + off, part);
        int err = net_xmit(frame, sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + part);
        if (err < 0) {
            return err;
        }
        off += part;
    } while (off < len);
    return 0;
}

// ===== IPv4 reassembly =====
//
// A few datagrams at a time come together from their fragments; the oldest gives way to a new
// one, and one not complete in IP_FRAG_TIMEOUT is dropped. Fragments that overlap drop the
// datagram, as on Linux: an overlap could otherwise rewrite what an earlier fragment said.

#define IP_FRAG_SLOTS   4
#define IP_FRAG_DATA    65536U                  // Room for the largest datagram's payload
#define IP_FRAG_BLOCKS  (IP_FRAG_DATA / 8)
#define IP_FRAG_TIMEOUT (30ULL * 1000 * NSEC_PER_MSEC)

struct ip_frag {
    uint8_t *data;      // NULL: the slot is free
    uint32_t src, dst;
    uint16_t id;
    uint8_t proto;
    uint64_t start_ns;
    size_t total;       // The payload's length, once its last fragment has come
    size_t blocks;      // 8-byte blocks received
    uint8_t got[IP_FRAG_BLOCKS / 8];
};

static struct ip_frag ip_frags[IP_FRAG_SLOTS];

static void ip_frag_free_locked(struct ip_frag *f)
{
    kfree(f->data);
    f->data = NULL;
}

// Add a fragment. Returns the whole payload, which the caller frees, once every part of it has
// come, else NULL.
static uint8_t *ip_reassemble(const struct ipv4_hdr *ip, const uint8_t *part, size_t len, size_t *out_len)
{
    uint16_t frag = ntohs(ip->frag_off);
    size_t off = (size_t)(frag & IP_OFFSET_MASK) * 8;
    bool more = (frag & IP_MF) != 0;
    if ((more && (len == 0 || len % 8 != 0)) || off + len > IP_FRAG_DATA - sizeof(struct ipv4_hdr)) {
        return NULL;
    }
    uint32_t src = ntohl(ip->src), dst = ntohl(ip->dst);
    uint16_t id = ntohs(ip->id);
    uint64_t now = monotonic_ns();
    uint8_t *done = NULL;

    spin_lock(&net_lock);
    struct ip_frag *f = NULL, *spare = NULL;
    for (int i = 0; i < IP_FRAG_SLOTS; i++) {
        struct ip_frag *o = &ip_frags[i];
        if (o->data && now - o->start_ns > IP_FRAG_TIMEOUT) {
            ip_frag_free_locked(o);
        }
        if (o->data && o->src == src && o->dst == dst && o->id == id && o->proto == ip->proto) {
            f = o;
        } else if (!spare || (spare->data && (!o->data || o->start_ns < spare->start_ns))) {
            spare = o;
        }
    }
    if (!f) {
        f = spare;
        if (f->data) {
            ip_frag_free_locked(f);
        }
        f->data = (uint8_t *)kmalloc(IP_FRAG_DATA);
        if (!f->data) {
            spin_unlock(&net_lock);
            return NULL;
        }
        f->src = src;
        f->dst = dst;
        f->id = id;
        f->proto = ip->proto;
        f->start_ns = now;
        f->total = 0;
        f->blocks = 0;
        memset(f->got, 0, sizeof(f->got));
    }
    if (!more) {
        if (f->total && f->total != off + len) {
            ip_frag_free_locked(f); // Two different ends: not one datagram
            spin_unlock(&net_lock);
            return NULL;
        }
        f->total = off + len;
    }
    if (f->total && off + len > f->total) {
        ip_frag_free_locked(f);
        spin_unlock(&net_lock);
        return NULL;
    }
    for (size_t b = off / 8; b < (off + len + 7) / 8; b++) {
        if (f->got[b / 8] & (1U << (b % 8))) {
            ip_frag_free_locked(f);
            spin_unlock(&net_lock);
            return NULL;
        }
    }
    memcpy(f->data + off, part, len);
    for (size_t b = off / 8; b < (off + len + 7) / 8; b++) {
        f->got[b / 8] |= (uint8_t)(1U << (b % 8));
        f->blocks++;
    }
    if (f->total && f->blocks == (f->total + 7) / 8) {
        done = f->data;
        *out_len = f->total;
        f->data = NULL;
    }
    spin_unlock(&net_lock);
    return done;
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
        return;
    }
    for (int i = 0; i < net_high_water; i++) {
        struct net_socket *s = &sockets[i];
        if (!s->in_use || s->type != SOCK_DGRAM || s->local_port != dst_port) {
            continue;
        }
        size_t cost = sizeof(struct udp_dgram) + len;
        size_t limit = (size_t)(s->base.rcvbuf > 0 ? s->base.rcvbuf : 65536);
        if (s->udp_count > 0 && s->udp_bytes + cost > limit) {
            return; // Receive buffer full; drop datagram
        }
        struct udp_dgram *dg = (struct udp_dgram *)kmalloc(cost);
        if (!dg) {
            return;
        }
        dg->next = NULL;
        dg->src_ip = src_ip_h;
        dg->src_port = src_port;
        dg->len = (uint16_t)len;
        if (len > 0) {
            memcpy(dg->data, data, len);
        }
        if (s->udp_tail) {
            s->udp_tail->next = dg;
        } else {
            s->udp_head = dg;
        }
        s->udp_tail = dg;
        s->udp_bytes += cost;
        s->udp_count++;
        proc_wakeup_io(s);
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

// ===== TCP =====
//
// External connections keep a control block with RFC 793 states, RFC 6298 retransmission timers,
// fast retransmit and NewReno recovery (RFC 5681/6582), out-of-order reassembly, window scaling
// (RFC 7323), and zero-window probes. Loopback connections bypass all of this: each side writes
// straight into the other's receive ring.

#define TCP_SND_SIZE      65536U
#define TCP_MSS           ((uint32_t)(VIRTIO_NET_MTU - sizeof(struct eth_hdr) - sizeof(struct ipv4_hdr) - sizeof(struct tcp_hdr)))
#define TCP_MSS_DEFAULT   536U
#define TCP_RCV_WSCALE    1
#define TCP_RTO_INIT      (1000 * NSEC_PER_MSEC)
#define TCP_RTO_MIN       (200 * NSEC_PER_MSEC)
#define TCP_RTO_MAX       (60000 * NSEC_PER_MSEC)
#define TCP_CLOCK_G       (10 * NSEC_PER_MSEC) // Clock granularity in the RTO formula
#define TCP_SYN_RETRIES   5
#define TCP_RETRIES       12
#define TCP_TIME_WAIT_LEN (60000 * NSEC_PER_MSEC) // 2 MSL, as on Linux
#define TCP_FIN_TIMEOUT   (60000 * NSEC_PER_MSEC) // For an orphan in FIN_WAIT_2
#define TCP_OOO_MAX       NET_TCP_RX_SIZE

static inline bool seq_lt(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

static inline bool seq_leq(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) <= 0;
}

#define seq_gt(a, b)  seq_lt(b, a)
#define seq_geq(a, b) seq_leq(b, a)

// Segments are built under net_lock and sent after it is dropped, since sending may wait for ARP.
struct tx_frame {
    struct tx_frame *next;
    uint32_t dst_ip;
    size_t len;
    uint8_t data[];
};

struct txq {
    struct tx_frame *head;
    struct tx_frame **tail;
};

static void txq_init(struct txq *q)
{
    q->head = NULL;
    q->tail = &q->head;
}

// Fault injection for tests: drop this many TCP segments per thousand, both ways.
static uint32_t net_loss_permille;
static uint64_t loss_state = 0x9e3779b97f4a7c15UL;

static bool net_lose(void)
{
    uint32_t permille = __atomic_load_n(&net_loss_permille, __ATOMIC_RELAXED);
    if (permille == 0) {
        return false;
    }
    uint64_t x = __atomic_load_n(&loss_state, __ATOMIC_RELAXED);
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    __atomic_store_n(&loss_state, x, __ATOMIC_RELAXED);
    return x % 1000 < permille;
}

uint32_t net_get_loss(void)
{
    return net_loss_permille;
}

void net_set_loss(uint32_t permille)
{
    __atomic_store_n(&net_loss_permille, permille > 1000 ? 1000 : permille, __ATOMIC_RELAXED);
}

static void txq_flush(struct txq *q)
{
    while (q->head) {
        struct tx_frame *f = q->head;
        q->head = f->next;
        if (!net_lose()) {
            send_ipv4_packet(f->dst_ip, IP_PROTO_TCP, f->data, f->len);
        }
        kfree(f);
    }
    q->tail = &q->head;
}

// Queue a segment. `wscale` >= 0 adds the window-scale option to a SYN, which always carries MSS.
// Data comes from the ring `ring` of TCP_SND_SIZE bytes, starting at `start`.
static void tcp_send_raw(struct txq *q, uint16_t lport, uint32_t pip, uint16_t pport, uint32_t seq, uint32_t ack,
                         uint8_t flags, uint16_t window, int wscale, const uint8_t *ring, uint32_t start, uint32_t len)
{
    size_t opt = !(flags & TCP_FLAG_SYN) ? 0 : wscale >= 0 ? 8 : 4;
    size_t seg_len = sizeof(struct tcp_hdr) + opt + len;
    struct tx_frame *f = (struct tx_frame *)kmalloc(sizeof(*f) + seg_len);
    f->next = NULL;
    f->dst_ip = pip;
    f->len = seg_len;
    struct tcp_hdr *th = (struct tcp_hdr *)f->data;
    th->src_port = htons(lport);
    th->dst_port = htons(pport);
    th->seq = htonl(seq);
    th->ack = (flags & TCP_FLAG_ACK) ? htonl(ack) : 0;
    th->data_off = (uint8_t)(((sizeof(struct tcp_hdr) + opt) / 4) << 4);
    th->flags = flags;
    th->window = htons(window);
    th->csum = 0;
    th->urgent = 0;
    uint8_t *o = f->data + sizeof(struct tcp_hdr);
    if (opt) {
        o[0] = 2; // MSS
        o[1] = 4;
        o[2] = (uint8_t)(TCP_MSS >> 8);
        o[3] = (uint8_t)TCP_MSS;
        if (opt == 8) {
            o[4] = 1; // NOP
            o[5] = 3; // Window scale
            o[6] = 3;
            o[7] = (uint8_t)wscale;
        }
    }
    if (len > 0) {
        start %= TCP_SND_SIZE;
        uint32_t first = TCP_SND_SIZE - start < len ? TCP_SND_SIZE - start : len;
        memcpy(o + opt, ring + start, first);
        memcpy(o + opt + first, ring, len - first);
    }
    th->csum = htons(tcp_udp_checksum(NET_LOCAL_IP, pip, IP_PROTO_TCP, f->data, seg_len));
    *q->tail = f;
    q->tail = &f->next;
}

static void tcp_send_reset(struct txq *q, uint16_t lport, uint32_t pip, uint16_t pport, uint32_t seq, uint32_t ack,
                           bool with_ack)
{
    tcp_send_raw(q, lport, pip, pport, seq, ack, TCP_FLAG_RST | (with_ack ? TCP_FLAG_ACK : 0), 0, -1, NULL, 0, 0);
}

// The receive window to advertise
static uint16_t tcp_window_locked(const struct net_socket *s, bool syn)
{
    uint32_t space = NET_TCP_RX_SIZE - (uint32_t)s->rx_count;
    if (!syn) {
        space >>= s->tcb->rcv_wscale;
    }
    return (uint16_t)(space > 65535 ? 65535 : space);
}

static void tcp_emit_locked(struct net_socket *s, struct txq *q, uint32_t seq, uint8_t flags, uint32_t len)
{
    struct tcb *t = s->tcb;
    bool syn = (flags & TCP_FLAG_SYN) != 0;
    int wscale = syn && (t->st == TCP_SYN_SENT || t->wscale_ok) ? TCP_RCV_WSCALE : -1;
    tcp_send_raw(q, s->local_port, s->peer_ip, s->peer_port, seq, t->rcv_nxt, flags, tcp_window_locked(s, syn), wscale,
                 t->sbuf, t->s_head + (seq - t->sbuf_seq), len);
}

static struct ktimer tcp_ktimer;
static uint64_t tcp_next_due = NO_DEADLINE;

static void tcp_ktimer_fire(struct ktimer *t, uint64_t count)
{
    (void)t;
    (void)count; // The interrupt itself runs net_timer_tick()
}

static void tcp_arm_locked(uint64_t when)
{
    if (when == 0 || when >= tcp_next_due) {
        return;
    }
    __atomic_store_n(&tcp_next_due, when, __ATOMIC_RELAXED);
    spin_lock(&proc_lock);
    tcp_ktimer.fire = tcp_ktimer_fire;
    timer_set_locked(&tcp_ktimer, CLOCK_MONOTONIC, true, when, 0);
    spin_unlock(&proc_lock);
}

static void tcp_set_rtx(struct tcb *t, uint64_t when)
{
    t->rtx_at = when;
    tcp_arm_locked(when);
}

static void tcp_set_close(struct tcb *t, uint64_t when)
{
    t->close_at = when;
    tcp_arm_locked(when);
}

static uint32_t tcp_iss(void)
{
    static uint32_t counter;
    counter += 64000;
    return (uint32_t)(monotonic_ns() / 4000) + counter * 2654435761U;
}

static void tcp_free_ooo(struct tcb *t)
{
    while (t->ooo) {
        struct ooo_seg *o = t->ooo;
        t->ooo = o->next;
        kfree(o);
    }
    t->ooo_bytes = 0;
}

static void tcb_free(struct tcb *t)
{
    if (t) {
        tcp_free_ooo(t);
        kfree(t->sbuf);
        kfree(t);
    }
}

static struct tcb *tcb_new(void)
{
    struct tcb *t = (struct tcb *)kzalloc(sizeof(*t));
    t->iss = tcp_iss();
    t->snd_una = t->iss;
    t->snd_nxt = t->snd_max = t->sbuf_seq = t->iss + 1;
    t->mss = TCP_MSS_DEFAULT;
    t->cwnd = 10 * TCP_MSS; // RFC 6928 initial window
    t->ssthresh = 0xffffffffU;
    t->rto = TCP_RTO_INIT;
    t->timing = true; // Time the handshake
    t->rtt_seq = t->iss;
    t->rtt_start = monotonic_ns();
    return t;
}

// The connection is over: free its buffers, and the socket too if no descriptor refers to it.
static void tcp_finish_locked(struct net_socket *s, int err)
{
    struct tcb *t = s->tcb;
    if (t->st == TCP_SYN_SENT) {
        s->connect_failed = true;
    }
    t->st = TCP_CLOSE;
    t->rtx_at = t->close_at = 0;
    tcp_free_ooo(t);
    if (err) {
        s->base.error = err;
    }
    s->state = SOCK_ST_CLOSED;
    s->peer_closed = true;
    proc_wakeup_io(s);
    if (s->orphan) {
        drop_socket_locked(s);
    }
}

static void tcp_rtt_sample(struct tcb *t, uint64_t r)
{
    if (!t->have_rtt) {
        t->srtt = r;
        t->rttvar = r / 2;
        t->have_rtt = true;
    } else {
        uint64_t delta = t->srtt > r ? t->srtt - r : r - t->srtt;
        t->rttvar = (3 * t->rttvar + delta) / 4;
        t->srtt = (7 * t->srtt + r) / 8;
    }
    uint64_t rto = t->srtt + (4 * t->rttvar > TCP_CLOCK_G ? 4 * t->rttvar : TCP_CLOCK_G);
    t->rto = rto < TCP_RTO_MIN ? TCP_RTO_MIN : rto > TCP_RTO_MAX ? TCP_RTO_MAX : rto;
}

static bool tcp_can_send(enum tcp_state st)
{
    return st == TCP_ESTABLISHED || st == TCP_CLOSE_WAIT || st == TCP_FIN_WAIT1 || st == TCP_CLOSING ||
           st == TCP_LAST_ACK;
}

// Send what the windows allow, then a pure ACK if one is owed and nothing carried it.
static void tcp_output_locked(struct net_socket *s, struct txq *q)
{
    struct tcb *t = s->tcb;
    bool sent = false;
    uint32_t data_end = t->sbuf_seq + t->s_len;
    while (tcp_can_send(t->st)) {
        uint32_t flight = t->snd_nxt - t->snd_una;
        uint32_t wnd = t->snd_wnd < t->cwnd ? t->snd_wnd : t->cwnd;
        uint32_t room = wnd > flight ? wnd - flight : 0;
        uint32_t avail = seq_lt(t->snd_nxt, data_end) ? data_end - t->snd_nxt : 0;
        uint32_t len = avail < t->mss ? avail : t->mss;
        len = len < room ? len : room;
        bool fin = t->fin_queued && seq_leq(t->snd_nxt, data_end) && t->snd_nxt + len == data_end;
        if (len == 0 && !fin) {
            break;
        }
        if (len > 0 && len < t->mss && len < avail && flight > 0) {
            break; // The window allows only part of a segment: wait for ACKs instead of a sliver
        }
        if (len > 0 && len < t->mss && flight > 0 && !s->base.nodelay && !t->fin_queued) {
            break; // Nagle: one small segment in flight at a time
        }
        uint8_t flags = TCP_FLAG_ACK | (len > 0 && len == avail ? TCP_FLAG_PSH : 0) | (fin ? TCP_FLAG_FIN : 0);
        tcp_emit_locked(s, q, t->snd_nxt, flags, len);
        sent = true;
        if (!t->timing && len > 0 && t->snd_nxt == t->snd_max) {
            t->timing = true;
            t->rtt_seq = t->snd_nxt;
            t->rtt_start = monotonic_ns();
        }
        t->snd_nxt += len + (fin ? 1 : 0);
        if (seq_gt(t->snd_nxt, t->snd_max)) {
            t->snd_max = t->snd_nxt;
        }
        if (!t->rtx_at) {
            tcp_set_rtx(t, monotonic_ns() + t->rto);
        }
        if (fin) {
            break;
        }
    }
    if (tcp_can_send(t->st) && t->snd_wnd == 0 && !t->rtx_at && seq_lt(t->snd_una, data_end)) {
        tcp_set_rtx(t, monotonic_ns() + t->rto); // Probe the zero window
    }
    if (t->ack_now && !sent && t->st != TCP_CLOSE && t->st != TCP_SYN_SENT) {
        tcp_emit_locked(s, q, t->snd_nxt, TCP_FLAG_ACK, 0);
    }
    t->ack_now = false;
}

// The application has no more to send: a FIN follows the queued data.
static void tcp_close_send_locked(struct net_socket *s, struct txq *q)
{
    struct tcb *t = s->tcb;
    if (t->fin_queued) {
        return;
    }
    t->fin_queued = true;
    if (t->st == TCP_ESTABLISHED) {
        t->st = TCP_FIN_WAIT1;
    } else if (t->st == TCP_CLOSE_WAIT) {
        t->st = TCP_LAST_ACK;
    }
    tcp_output_locked(s, q);
}

static void tcp_timer_locked(struct net_socket *s, struct txq *q, uint64_t now)
{
    struct tcb *t = s->tcb;
    if (t->close_at && now >= t->close_at) {
        tcp_finish_locked(s, 0); // TIME_WAIT is over, or an orphan waited too long in FIN_WAIT_2
        return;
    }
    if (!t->rtx_at || now < t->rtx_at) {
        return;
    }
    t->rtx_at = 0;
    bool syn = t->st == TCP_SYN_SENT || t->st == TCP_SYN_RECV;
    uint32_t data_end = t->sbuf_seq + t->s_len;
    bool probe = !syn && t->snd_wnd == 0 && seq_lt(t->snd_una, data_end);
    if (++t->retries > (syn ? TCP_SYN_RETRIES : TCP_RETRIES)) {
        if (t->st == TCP_SYN_RECV) {
            drop_socket_locked(s);
        } else {
            tcp_finish_locked(s, ETIMEDOUT);
        }
        return;
    }
    t->rto = t->rto * 2 > TCP_RTO_MAX ? TCP_RTO_MAX : t->rto * 2;
    t->timing = false; // Karn: no samples from retransmitted data
    if (t->st == TCP_SYN_SENT) {
        tcp_emit_locked(s, q, t->iss, TCP_FLAG_SYN, 0);
    } else if (t->st == TCP_SYN_RECV) {
        tcp_emit_locked(s, q, t->iss, TCP_FLAG_SYN | TCP_FLAG_ACK, 0);
    } else if (probe) {
        tcp_emit_locked(s, q, t->snd_una, TCP_FLAG_ACK, 1);
        if (t->snd_nxt == t->snd_una) {
            t->snd_nxt++;
            if (seq_gt(t->snd_nxt, t->snd_max)) {
                t->snd_max = t->snd_nxt;
            }
        }
    } else if (tcp_can_send(t->st)) {
        uint32_t flight = t->snd_max - t->snd_una;
        t->ssthresh = flight / 2 > 2 * t->mss ? flight / 2 : 2 * t->mss;
        t->cwnd = t->mss;
        t->in_recovery = false;
        t->dupacks = 0;
        t->snd_nxt = t->snd_una; // Go back and resend from the first unacknowledged byte
        tcp_output_locked(s, q);
    }
    if (!t->rtx_at && t->st != TCP_CLOSE && (syn || probe || t->snd_una != t->snd_max)) {
        tcp_set_rtx(t, now + t->rto);
    }
}

// Run due TCP timers. Called from the timer interrupt.
void net_timer_tick(void)
{
    uint64_t now = monotonic_ns();
    if (now < __atomic_load_n(&tcp_next_due, __ATOMIC_RELAXED)) {
        return;
    }
    struct txq q;
    txq_init(&q);
    spin_lock(&net_lock);
    __atomic_store_n(&tcp_next_due, NO_DEADLINE, __ATOMIC_RELAXED);
    uint64_t next = NO_DEADLINE;
    for (int i = 0; i < net_high_water; i++) {
        struct net_socket *s = &sockets[i];
        if (!s->in_use || !s->tcb || s->tcb->st == TCP_CLOSE) {
            continue;
        }
        tcp_timer_locked(s, &q, now);
        if (s->in_use && s->tcb && s->tcb->st != TCP_CLOSE) {
            uint64_t a = s->tcb->rtx_at, b = s->tcb->close_at;
            next = a && a < next ? a : next;
            next = b && b < next ? b : next;
        }
    }
    tcp_arm_locked(next);
    spin_unlock(&net_lock);
    txq_flush(&q);
}

static void tcp_parse_options(const struct tcp_hdr *th, size_t hdr_len, uint32_t *mss, int *wscale)
{
    const uint8_t *o = (const uint8_t *)th + sizeof(*th);
    const uint8_t *end = (const uint8_t *)th + hdr_len;
    *mss = TCP_MSS_DEFAULT;
    *wscale = -1;
    while (o < end && *o != 0) {
        if (*o == 1) {
            o++;
            continue;
        }
        if (o + 1 >= end || o[1] < 2 || o + o[1] > end) {
            break;
        }
        if (o[0] == 2 && o[1] == 4) {
            *mss = (uint32_t)o[2] << 8 | o[3];
        } else if (o[0] == 3 && o[1] == 3) {
            *wscale = o[2] > 14 ? 14 : o[2];
        }
        o += o[1];
    }
}

// Take the peer's options from its SYN.
static void tcp_apply_syn_options(struct tcb *t, const struct tcp_hdr *th, size_t hdr_len)
{
    uint32_t mss;
    int wscale;
    tcp_parse_options(th, hdr_len, &mss, &wscale);
    t->mss = mss < TCP_MSS ? (mss < 64 ? 64 : mss) : TCP_MSS;
    t->cwnd = 10 * t->mss;
    if (wscale >= 0) {
        t->wscale_ok = true;
        t->snd_wscale = (uint8_t)wscale;
        t->rcv_wscale = TCP_RCV_WSCALE;
    }
}

// Queue received stream data. Returns how much fit; the caller must not acknowledge the rest.
static size_t tcp_rx_push_locked(struct net_socket *s, const uint8_t *data, size_t len)
{
    if (!s->rx_buf) {
        s->rx_buf = (uint8_t *)kmalloc(NET_TCP_RX_SIZE);
    }
    size_t space = NET_TCP_RX_SIZE - s->rx_count;
    size_t n = len < space ? len : space;
    size_t first = NET_TCP_RX_SIZE - s->rx_tail < n ? NET_TCP_RX_SIZE - s->rx_tail : n;
    memcpy(s->rx_buf + s->rx_tail, data, first);
    memcpy(s->rx_buf, data + first, n - first);
    s->rx_tail = (s->rx_tail + n) % NET_TCP_RX_SIZE;
    s->rx_count += n;
    if (n > 0) {
        proc_wakeup_io(s);
    }
    return n;
}

static void tcp_fin_received_locked(struct net_socket *s)
{
    struct tcb *t = s->tcb;
    t->rcv_nxt++;
    s->peer_closed = true;
    proc_wakeup_io(s);
    bool fin_acked = t->fin_queued && t->snd_una == t->sbuf_seq + t->s_len + 1;
    switch (t->st) {
    case TCP_ESTABLISHED:
        t->st = TCP_CLOSE_WAIT;
        break;
    case TCP_FIN_WAIT1:
        t->st = fin_acked ? TCP_TIME_WAIT : TCP_CLOSING;
        break;
    case TCP_FIN_WAIT2:
        t->st = TCP_TIME_WAIT;
        break;
    default:
        break;
    }
    if (t->st == TCP_TIME_WAIT) {
        t->rtx_at = 0;
        tcp_set_close(t, monotonic_ns() + TCP_TIME_WAIT_LEN);
    }
}

// Store a segment that arrived ahead of a gap, in sequence order.
static void tcp_ooo_insert(struct tcb *t, uint32_t seq, const uint8_t *data, uint32_t len, bool fin)
{
    if (t->ooo_bytes + len > TCP_OOO_MAX) {
        return; // The peer sends it again
    }
    struct ooo_seg **pp = &t->ooo;
    while (*pp && seq_lt((*pp)->seq, seq)) {
        pp = &(*pp)->next;
    }
    if (*pp && (*pp)->seq == seq && (*pp)->len >= len) {
        return; // A duplicate
    }
    struct ooo_seg *o = (struct ooo_seg *)kmalloc(sizeof(*o) + len);
    o->seq = seq;
    o->len = len;
    o->fin = fin;
    memcpy(o->data, data, len);
    o->next = *pp;
    *pp = o;
    t->ooo_bytes += len;
}

// Move stored segments that the newly received data made contiguous into the receive ring.
static void tcp_ooo_drain_locked(struct net_socket *s)
{
    struct tcb *t = s->tcb;
    while (t->ooo && seq_leq(t->ooo->seq, t->rcv_nxt)) {
        struct ooo_seg *o = t->ooo;
        uint32_t skip = t->rcv_nxt - o->seq;
        if (skip < o->len) {
            uint32_t want = o->len - skip;
            uint32_t n = s->orphan ? want : (uint32_t)tcp_rx_push_locked(s, o->data + skip, want);
            t->rcv_nxt += n;
            if (n < want) {
                return; // The ring is full; the rest stays queued
            }
        }
        bool fin = o->fin && skip <= o->len;
        t->ooo = o->next;
        t->ooo_bytes -= o->len;
        kfree(o);
        if (fin) {
            tcp_free_ooo(t);
            tcp_fin_received_locked(s);
            return;
        }
    }
}

static void tcp_data_locked(struct net_socket *s, uint32_t seq, const uint8_t *data, uint32_t len, bool fin)
{
    struct tcb *t = s->tcb;
    t->ack_now = true;
    if (t->st != TCP_ESTABLISHED && t->st != TCP_FIN_WAIT1 && t->st != TCP_FIN_WAIT2) {
        if (t->st == TCP_TIME_WAIT && fin) {
            tcp_set_close(t, monotonic_ns() + TCP_TIME_WAIT_LEN); // The peer missed our ACK
        }
        return; // The peer's FIN came already; this is a retransmission
    }
    if (seq_lt(seq, t->rcv_nxt)) {
        uint32_t skip = t->rcv_nxt - seq;
        if (skip > len || (skip == len && !fin)) {
            return; // Old data
        }
        seq += skip;
        data += skip;
        len -= skip;
    }
    uint32_t window = NET_TCP_RX_SIZE - (uint32_t)s->rx_count;
    if (seq != t->rcv_nxt) {
        if (seq - t->rcv_nxt + len <= window + t->ooo_bytes && len > 0) {
            tcp_ooo_insert(t, seq, data, len, fin); // Ahead of a gap: answered with a duplicate ACK
        }
        return;
    }
    uint32_t n = s->orphan ? len : (uint32_t)tcp_rx_push_locked(s, data, len);
    t->rcv_nxt += n;
    if (n < len) {
        return; // Beyond the window: dropped, and sent again once the window opens
    }
    if (fin) {
        tcp_free_ooo(t);
        tcp_fin_received_locked(s);
    } else {
        tcp_ooo_drain_locked(s);
    }
}

// Process the acknowledgement and window of a segment in a synchronized state.
static void tcp_ack_locked(struct net_socket *s, struct txq *q, uint32_t seq, uint32_t ack, uint16_t raw_wnd,
                           bool has_data)
{
    struct tcb *t = s->tcb;
    if (seq_gt(ack, t->snd_max)) {
        t->ack_now = true; // Acknowledges something never sent
        return;
    }
    uint32_t wnd = (uint32_t)raw_wnd << t->snd_wscale;
    bool window_changed = false;
    if (seq_lt(t->snd_wl1, seq) || (t->snd_wl1 == seq && seq_leq(t->snd_wl2, ack))) {
        window_changed = wnd != t->snd_wnd;
        t->snd_wnd = wnd;
        t->snd_wl1 = seq;
        t->snd_wl2 = ack;
    }
    if (t->snd_wnd == 0) {
        t->retries = 0; // The peer answers our window probes
    }
    uint64_t now = monotonic_ns();
    if (seq_gt(ack, t->snd_una)) {
        uint32_t acked = ack - t->snd_una;
        if (t->timing && seq_gt(ack, t->rtt_seq)) {
            tcp_rtt_sample(t, now - t->rtt_start);
            t->timing = false;
        }
        uint32_t data_acked = acked < t->s_len ? acked : t->s_len;
        t->s_head = (t->s_head + data_acked) % TCP_SND_SIZE;
        t->s_len -= data_acked;
        t->sbuf_seq += data_acked;
        t->snd_una = ack;
        if (seq_lt(t->snd_nxt, t->snd_una)) {
            t->snd_nxt = t->snd_una;
        }
        t->retries = 0;
        if (t->in_recovery) {
            if (seq_geq(ack, t->recover)) {
                uint32_t flight = t->snd_max - t->snd_una;
                t->in_recovery = false;
                t->cwnd = t->ssthresh < flight + t->mss ? t->ssthresh : flight + t->mss;
            } else {
                // NewReno partial ACK: the next hole is lost too
                uint32_t left = t->sbuf_seq + t->s_len - t->snd_una;
                tcp_emit_locked(s, q, t->snd_una, TCP_FLAG_ACK, left < t->mss ? left : t->mss);
                t->cwnd = t->cwnd > acked ? t->cwnd - acked + t->mss : t->mss;
            }
        } else if (t->cwnd < t->ssthresh) {
            t->cwnd += acked < t->mss ? acked : t->mss;
        } else {
            uint32_t inc = t->mss * t->mss / t->cwnd;
            t->cwnd += inc ? inc : 1;
        }
        t->dupacks = 0;
        t->rtx_at = 0;
        if (t->snd_una != t->snd_max) {
            tcp_set_rtx(t, now + t->rto);
        }
        proc_wakeup_io(s); // Room in the send buffer
        bool fin_acked = t->fin_queued && t->snd_una == t->sbuf_seq + t->s_len + 1;
        if (fin_acked && t->st == TCP_FIN_WAIT1) {
            t->st = TCP_FIN_WAIT2;
            if (s->orphan) {
                tcp_set_close(t, now + TCP_FIN_TIMEOUT);
            }
        } else if (fin_acked && t->st == TCP_CLOSING) {
            t->st = TCP_TIME_WAIT;
            tcp_set_close(t, now + TCP_TIME_WAIT_LEN);
        } else if (fin_acked && t->st == TCP_LAST_ACK) {
            tcp_finish_locked(s, 0);
        }
    } else if (ack == t->snd_una && !has_data && !window_changed && t->snd_max != t->snd_una) {
        uint32_t flight = t->snd_max - t->snd_una;
        if (++t->dupacks == 3 && !t->in_recovery) {
            // Fast retransmit (RFC 5681), then NewReno recovery until `recover` is acknowledged.
            t->ssthresh = flight / 2 > 2 * t->mss ? flight / 2 : 2 * t->mss;
            t->recover = t->snd_max;
            t->in_recovery = true;
            t->timing = false;
            uint32_t left = t->sbuf_seq + t->s_len - t->snd_una;
            if (left > 0) {
                tcp_emit_locked(s, q, t->snd_una, TCP_FLAG_ACK, left < t->mss ? left : t->mss);
            } else if (t->fin_queued) {
                tcp_emit_locked(s, q, t->snd_una, TCP_FLAG_FIN | TCP_FLAG_ACK, 0);
            }
            t->cwnd = t->ssthresh + 3 * t->mss;
        } else if (t->dupacks > 3 && t->in_recovery) {
            t->cwnd += t->mss; // Each duplicate means a segment left the network
        }
    }
}

static struct net_socket *tcp_lookup_locked(uint16_t lport, uint32_t pip, uint16_t pport)
{
    for (int i = 0; i < net_high_water; i++) {
        struct net_socket *s = &sockets[i];
        if (s->in_use && s->tcb && s->tcb->st != TCP_CLOSE && s->local_port == lport && s->peer_ip == pip &&
            s->peer_port == pport) {
            return s;
        }
    }
    return NULL;
}

// A SYN for a listening socket: answer with SYN|ACK from a new socket, which waits for the
// peer's ACK in SYN_RECV. A full accept queue, and the SYN is ignored: the peer sends it again.
// Half-open connections have a queue of their own, where a new SYN takes the place of the oldest:
// SYNs that are never answered (a flood) then cannot keep the peers that do answer out.
static void passive_open_locked(struct txq *q, uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                                const struct tcp_hdr *th, size_t hdr_len)
{
    uint32_t seq = ntohl(th->seq);
    int listener = -1;
    for (int i = 0; i < net_high_water; i++) {
        const struct net_socket *s = &sockets[i];
        if (s->in_use && s->type == SOCK_STREAM && s->state == SOCK_ST_LISTENING && s->local_port == dst_port &&
            (s->local_ip == 0 || s->local_ip == NET_LOCAL_IP)) {
            listener = i;
            break;
        }
    }
    if (listener < 0) {
        tcp_send_reset(q, dst_port, src_ip, src_port, 0, seq + 1, true); // Connection refused
        return;
    }
    if (sockets[listener].accept_count >= sockets[listener].accept_backlog) {
        return;
    }
    int half_open = 0;
    struct net_socket *oldest = NULL;
    for (int i = 0; i < net_high_water; i++) {
        struct net_socket *o = &sockets[i];
        if (o->in_use && o->state == SOCK_ST_SYN_RCVD && o->listener_idx == listener) {
            half_open++;
            oldest = !oldest || o->order < oldest->order ? o : oldest;
        }
    }
    if (half_open >= NET_SYN_MAX) {
        drop_socket_locked(oldest);
    }
    int idx = alloc_socket_locked(SOCK_STREAM);
    if (idx < 0) {
        return;
    }
    struct net_socket *c = &sockets[idx];
    c->state = SOCK_ST_SYN_RCVD;
    c->order = ++order_next;
    c->listener_idx = listener;
    c->local_ip = NET_LOCAL_IP;
    c->local_port = dst_port;
    c->peer_ip = src_ip;
    c->peer_port = src_port;
    c->base.nodelay = sockets[listener].base.nodelay;
    c->base.bool_opts = sockets[listener].base.bool_opts;
    struct tcb *t = c->tcb = tcb_new();
    t->st = TCP_SYN_RECV;
    t->rcv_nxt = seq + 1;
    t->snd_wnd = ntohs(th->window);
    t->snd_wl1 = seq;
    tcp_apply_syn_options(t, th, hdr_len);
    tcp_emit_locked(c, q, t->iss, TCP_FLAG_SYN | TCP_FLAG_ACK, 0);
    tcp_set_rtx(t, monotonic_ns() + t->rto);
}

// The ACK that completes a passive open. Returns false if the connection was dropped.
static bool passive_open_done_locked(struct net_socket *s, struct txq *q)
{
    struct tcb *t = s->tcb;
    struct net_socket *l = &sockets[s->listener_idx];
    if (!l->in_use || l->state != SOCK_ST_LISTENING || l->local_port != s->local_port ||
        !l->accept_q || l->accept_count >= l->accept_backlog) {
        tcp_send_reset(q, s->local_port, s->peer_ip, s->peer_port, t->snd_nxt, 0, false);
        drop_socket_locked(s);
        return false;
    }
    t->st = TCP_ESTABLISHED;
    t->snd_una = t->iss + 1;
    t->rtx_at = 0;
    t->retries = 0;
    s->state = SOCK_ST_ESTABLISHED;
    l->accept_q[l->accept_tail] = (int)(s - sockets);
    l->accept_tail = (l->accept_tail + 1) % l->accept_cap;
    l->accept_count++;
    proc_wakeup_io(l);
    return true;
}

static void tcp_input_locked(struct net_socket *s, struct txq *q, const struct tcp_hdr *th, size_t hdr_len,
                             const uint8_t *payload, uint32_t len)
{
    struct tcb *t = s->tcb;
    uint32_t seq = ntohl(th->seq);
    uint32_t ack = ntohl(th->ack);
    uint8_t flags = th->flags;
    uint16_t wnd = ntohs(th->window);

    if (t->st == TCP_SYN_SENT) {
        bool ack_ok = (flags & TCP_FLAG_ACK) && ack == t->iss + 1;
        if ((flags & TCP_FLAG_ACK) && !ack_ok) {
            if (!(flags & TCP_FLAG_RST)) {
                tcp_send_reset(q, s->local_port, s->peer_ip, s->peer_port, ack, 0, false);
            }
            return;
        }
        if (flags & TCP_FLAG_RST) {
            if (ack_ok) {
                tcp_finish_locked(s, ECONNREFUSED);
            }
            return;
        }
        if ((flags & TCP_FLAG_SYN) && ack_ok) {
            tcp_apply_syn_options(t, th, hdr_len);
            t->rcv_nxt = seq + 1;
            t->snd_una = ack;
            t->snd_wnd = wnd; // Never scaled in a SYN
            t->snd_wl1 = seq;
            t->snd_wl2 = ack;
            if (t->timing && t->retries == 0) {
                tcp_rtt_sample(t, monotonic_ns() - t->rtt_start);
            }
            t->timing = false;
            t->retries = 0;
            t->rtx_at = 0;
            t->st = TCP_ESTABLISHED;
            s->state = SOCK_ST_ESTABLISHED;
            t->ack_now = true;
            proc_wakeup_io(s);
            tcp_output_locked(s, q);
        }
        return;
    }

    if (t->st == TCP_SYN_RECV) {
        if (flags & TCP_FLAG_RST) {
            drop_socket_locked(s);
            return;
        }
        if (flags & TCP_FLAG_SYN) { // Our SYN|ACK was lost; send it again
            tcp_emit_locked(s, q, t->iss, TCP_FLAG_SYN | TCP_FLAG_ACK, 0);
            return;
        }
        if (!(flags & TCP_FLAG_ACK) || ack != t->iss + 1) {
            return;
        }
        if (t->timing && t->retries == 0) {
            tcp_rtt_sample(t, monotonic_ns() - t->rtt_start);
        }
        t->timing = false;
        t->snd_wnd = (uint32_t)wnd << t->snd_wscale;
        t->snd_wl1 = seq;
        t->snd_wl2 = ack;
        if (!passive_open_done_locked(s, q)) {
            return;
        }
        // Established; the ACK may carry data, handled below
    }

    if ((flags & TCP_FLAG_RST) && t->st == TCP_TIME_WAIT) {
        return; // RFC 1337: a reset must not cut TIME_WAIT short
    }
    if (flags & TCP_FLAG_RST) {
        uint32_t window = NET_TCP_RX_SIZE - (uint32_t)s->rx_count;
        if (seq_geq(seq, t->rcv_nxt) && seq_lt(seq, t->rcv_nxt + (window ? window : 1))) {
            tcp_finish_locked(s, t->st == TCP_CLOSE_WAIT ? EPIPE : ECONNRESET);
        }
        return;
    }
    if (flags & TCP_FLAG_SYN) {
        t->ack_now = true; // RFC 5961 challenge ACK
        tcp_output_locked(s, q);
        return;
    }
    if (!(flags & TCP_FLAG_ACK)) {
        return;
    }
    tcp_ack_locked(s, q, seq, ack, wnd, len > 0 || (flags & TCP_FLAG_FIN));
    if (!s->in_use || s->tcb != t || t->st == TCP_CLOSE) {
        return; // The ACK finished the connection
    }
    if (len > 0 || (flags & TCP_FLAG_FIN)) {
        tcp_data_locked(s, seq, payload, len, (flags & TCP_FLAG_FIN) != 0);
    }
    tcp_output_locked(s, q);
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
    uint32_t payload_len = (uint32_t)(len - hdr_len);
    uint8_t flags = th->flags;

    struct txq q;
    txq_init(&q);
    spin_lock(&net_lock);
    struct net_socket *s = tcp_lookup_locked(dst_port, src_ip_h, src_port);
    if (s && s->tcb->st == TCP_TIME_WAIT && (flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == TCP_FLAG_SYN &&
        seq_gt(seq, s->tcb->rcv_nxt)) {
        if (s->orphan) {
            drop_socket_locked(s); // The peer reuses the port pair for a new connection
        } else {
            tcp_finish_locked(s, 0); // Keep s->base.ops valid while a file descriptor is still open
        }
        s = NULL;
    }
    if (s) {
        tcp_input_locked(s, &q, th, hdr_len, pkt + hdr_len, payload_len);
    } else if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK | TCP_FLAG_RST)) == TCP_FLAG_SYN) {
        passive_open_locked(&q, src_ip_h, src_port, dst_port, th, hdr_len);
    } else if (!(flags & TCP_FLAG_RST)) {
        // Nothing here has this connection: tell the peer, as RFC 793 asks.
        if (flags & TCP_FLAG_ACK) {
            tcp_send_reset(&q, dst_port, src_ip_h, src_port, ntohl(th->ack), 0, false);
        } else {
            tcp_send_reset(&q, dst_port, src_ip_h, src_port, 0,
                           seq + payload_len + ((flags & TCP_FLAG_SYN) ? 1 : 0) + ((flags & TCP_FLAG_FIN) ? 1 : 0), true);
        }
    }
    spin_unlock(&net_lock);
    txq_flush(&q);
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
        __atomic_fetch_add(&eth_rx_packets, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&eth_rx_bytes, (uint64_t)n, __ATOMIC_RELAXED);
        TRACE(TRACE_NET_RX, n, 0, 0);
        const struct eth_hdr *eth = (const struct eth_hdr *)frame;
        uint16_t etype = ntohs(eth->ethertype);
        const uint8_t *payload = frame + sizeof(struct eth_hdr);
        size_t plen = (size_t)n - sizeof(struct eth_hdr);
        if (__atomic_load_n(&packet_sockets, __ATOMIC_RELAXED)) {
            spin_lock(&net_lock);
            packet_deliver_locked(eth, payload, plen);
            spin_unlock(&net_lock);
        }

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
            uint8_t *whole = NULL;
            if (ntohs(ip->frag_off) & (IP_MF | IP_OFFSET_MASK)) {
                whole = ip_reassemble(ip, l4, l4_len, &l4_len);
                if (!whole) {
                    continue;
                }
                l4 = whole;
            }
            if (ip->proto == IP_PROTO_ICMP) {
                handle_icmp_packet(src_ip, l4, l4_len);
            } else if (ip->proto == IP_PROTO_UDP) {
                handle_udp_packet(src_ip, dst_ip, l4, l4_len);
            } else if (ip->proto == IP_PROTO_TCP && !net_lose()) {
                handle_tcp_packet(src_ip, l4, l4_len);
            }
            kfree(whole);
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
        printf("[INIT] VirtIO-net ready: mac=%02x:%02x:%02x:%02x:%02x:%02x ip=10.0.2.15 gw=10.0.2.2\n",
               local_mac[0], local_mac[1], local_mac[2],
               local_mac[3], local_mac[4], local_mac[5]);
    } else {
        printf("[INIT] VirtIO-net not attached (loopback-only networking active)\n");
    }
}

// ===== Interfaces, routes, and /proc/net =====

#define SIOCADDRT      0x890B
#define SIOCDELRT      0x890C
#define SIOCGIFNAME    0x8910
#define SIOCGIFCONF    0x8912
#define SIOCGIFFLAGS   0x8913
#define SIOCSIFFLAGS   0x8914
#define SIOCGIFADDR    0x8915
#define SIOCSIFADDR    0x8916
#define SIOCGIFDSTADDR 0x8917
#define SIOCGIFBRDADDR 0x8919
#define SIOCSIFBRDADDR 0x891a
#define SIOCGIFNETMASK 0x891b
#define SIOCSIFNETMASK 0x891c
#define SIOCGIFMETRIC  0x891d
#define SIOCGIFMTU     0x8921
#define SIOCSIFMTU     0x8922
#define SIOCGIFHWADDR  0x8927
#define SIOCGIFINDEX   0x8933
#define SIOCGIFTXQLEN  0x8942

#define IFF_UP        0x1
#define IFF_BROADCAST 0x2
#define IFF_LOOPBACK  0x8
#define IFF_RUNNING   0x40
#define IFF_MULTICAST 0x1000
#define RTF_UP        0x1
#define RTF_GATEWAY   0x2

#define ARPHRD_ETHER    1
#define ARPHRD_LOOPBACK 772

struct ifreq {
    char name[16];
    union {
        struct sockaddr_in addr;
        int16_t flags;
        int32_t ivalue;
        struct {
            uint16_t family;
            uint8_t data[14];
        } hwaddr;
        uint8_t pad[24];
    };
};

struct ifconf {
    int32_t len;
    int32_t pad;
    uint64_t buf;
};

struct rtentry {
    uint64_t pad1;
    struct sockaddr_in dst;
    struct sockaddr_in gateway;
    struct sockaddr_in genmask;
    uint16_t flags;
    uint8_t rest[62];
};

// Interface 1 is lo, 2 is eth0 when the device exists.
static int if_by_name(const char *name)
{
    if (strcmp(name, "lo") == 0) {
        return 1;
    }
    if (strcmp(name, "eth0") == 0 && virtio_net_ready()) {
        return 2;
    }
    return 0;
}

static void if_fill(struct ifreq *r, int index, unsigned long req)
{
    bool lo = index == 1;
    uint32_t ip = lo ? NET_LOOPBACK : NET_LOCAL_IP;
    uint32_t mask = lo ? 0xff000000U : NET_NETMASK;
    memset(&r->pad, 0, sizeof(r->pad));
    switch (req) {
    case SIOCGIFFLAGS:
        r->flags = (int16_t)(lo ? IFF_UP | IFF_LOOPBACK | IFF_RUNNING
                                : (eth_up ? IFF_UP | IFF_RUNNING : 0) | IFF_BROADCAST | IFF_MULTICAST);
        break;
    case SIOCGIFADDR:
    case SIOCGIFDSTADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR: {
        uint32_t v = req == SIOCGIFNETMASK ? mask : req == SIOCGIFBRDADDR ? (lo ? 0 : ip | ~mask) : ip;
        r->addr.sin_family = AF_INET;
        r->addr.sin_addr = htonl(v);
        break;
    }
    case SIOCGIFMTU:
        r->ivalue = lo ? 65536 : 1500;
        break;
    case SIOCGIFTXQLEN:
        r->ivalue = 1000;
        break;
    case SIOCGIFHWADDR:
        r->hwaddr.family = lo ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
        if (!lo) {
            memcpy(r->hwaddr.data, local_mac, 6);
        }
        break;
    case SIOCGIFINDEX:
        r->ivalue = index;
        break;
    default: // SIOCGIFMETRIC
        break;
    }
}

static bool net_user_copy_in(void *dst, vaddr_t va, size_t len)
{
    return copy_from_user(proc_current()->root_pt, dst, va, len);
}

static bool net_user_copy_out(vaddr_t va, const void *src, size_t len)
{
    return copy_to_user(proc_current()->root_pt, va, src, len);
}

// Interface and route ioctls, on any AF_INET or AF_PACKET socket
static int net_if_ioctl(unsigned long req, vaddr_t arg_va)
{
    if (req == SIOCGIFCONF) {
        struct ifconf ic;
        if (!net_user_copy_in(&ic, arg_va, sizeof(ic))) {
            return -EFAULT;
        }
        int count = virtio_net_ready() ? 2 : 1;
        if (ic.buf == 0) {
            ic.len = count * (int32_t)sizeof(struct ifreq);
        } else {
            int n = 0;
            for (int i = 1; i <= count && (n + 1) * (int)sizeof(struct ifreq) <= ic.len; i++, n++) {
                struct ifreq r;
                memset(&r, 0, sizeof(r));
                strcpy(r.name, i == 1 ? "lo" : "eth0");
                if_fill(&r, i, SIOCGIFADDR);
                if (!net_user_copy_out(ic.buf + (uint64_t)n * sizeof(r), &r, sizeof(r))) {
                    return -EFAULT;
                }
            }
            ic.len = n * (int32_t)sizeof(struct ifreq);
        }
        return net_user_copy_out(arg_va, &ic, sizeof(ic)) ? 0 : -EFAULT;
    }
    if (req == SIOCADDRT || req == SIOCDELRT) {
        struct rtentry rt;
        if (!net_user_copy_in(&rt, arg_va, sizeof(rt))) {
            return -EFAULT;
        }
        if (proc_current()->group->euid != 0) {
            return -EPERM;
        }
        // Only the default route can change: the subnet route follows the address.
        if (rt.dst.sin_addr != 0 || rt.genmask.sin_addr != 0) {
            return req == SIOCADDRT ? 0 : -ESRCH;
        }
        spin_lock(&net_lock);
        int err = 0;
        if (req == SIOCDELRT) {
            err = NET_GATEWAY_IP ? 0 : -ESRCH;
            NET_GATEWAY_IP = 0;
        } else if (!(rt.flags & RTF_GATEWAY)) {
            err = -ENETUNREACH;
        } else {
            NET_GATEWAY_IP = ntohl(rt.gateway.sin_addr);
        }
        spin_unlock(&net_lock);
        return err;
    }
    struct ifreq r;
    if (!net_user_copy_in(&r, arg_va, sizeof(r))) {
        return -EFAULT;
    }
    if (req == SIOCGIFNAME) {
        if (r.ivalue < 1 || r.ivalue > (virtio_net_ready() ? 2 : 1)) {
            return -ENODEV;
        }
        memset(r.name, 0, sizeof(r.name));
        strcpy(r.name, r.ivalue == 1 ? "lo" : "eth0");
        return net_user_copy_out(arg_va, &r, sizeof(r)) ? 0 : -EFAULT;
    }
    r.name[15] = '\0';
    int index = if_by_name(r.name);
    if (index == 0) {
        return -ENODEV;
    }
    switch (req) {
    case SIOCGIFFLAGS:
    case SIOCGIFADDR:
    case SIOCGIFDSTADDR:
    case SIOCGIFBRDADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFMETRIC:
    case SIOCGIFMTU:
    case SIOCGIFHWADDR:
    case SIOCGIFINDEX:
    case SIOCGIFTXQLEN:
        spin_lock(&net_lock);
        if_fill(&r, index, req);
        spin_unlock(&net_lock);
        return net_user_copy_out(arg_va, &r, sizeof(r)) ? 0 : -EFAULT;
    case SIOCSIFFLAGS:
    case SIOCSIFADDR:
    case SIOCSIFNETMASK:
    case SIOCSIFBRDADDR:
    case SIOCSIFMTU:
        if (proc_current()->group->euid != 0) {
            return -EPERM;
        }
        if (index == 1) {
            return req == SIOCSIFFLAGS || req == SIOCSIFMTU ? 0 : -EINVAL; // lo is fixed
        }
        spin_lock(&net_lock);
        if (req == SIOCSIFFLAGS) {
            eth_up = (r.flags & IFF_UP) != 0;
        } else if (req == SIOCSIFADDR) {
            uint32_t ip = ntohl(r.addr.sin_addr);
            NET_LOCAL_IP = ip;
            // A new address brings its classful mask, as on Linux; the gateway must be on it.
            NET_NETMASK = ip >> 24 < 128 ? 0xff000000U : ip >> 24 < 192 ? 0xffff0000U : 0xffffff00U;
            if ((NET_GATEWAY_IP & NET_NETMASK) != (ip & NET_NETMASK)) {
                NET_GATEWAY_IP = 0;
            }
        } else if (req == SIOCSIFNETMASK) {
            NET_NETMASK = ntohl(r.addr.sin_addr);
        }
        spin_unlock(&net_lock);
        return 0;
    default:
        return -ENOTTY;
    }
}

struct ntext {
    char *buf;
    size_t len, max;
};

static void nt_char(struct ntext *t, char c)
{
    if (t->len < t->max) {
        t->buf[t->len++] = c;
    }
}

static void nt_str(struct ntext *t, const char *s)
{
    while (*s) {
        nt_char(t, *s++);
    }
}

// Decimal, right-aligned in `width` columns
static void nt_num(struct ntext *t, uint64_t v, int width)
{
    char d[24];
    int n = 0;
    do {
        d[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    for (int i = n; i < width; i++) {
        nt_char(t, ' ');
    }
    while (n) {
        nt_char(t, d[--n]);
    }
}

static void nt_hex(struct ntext *t, uint64_t v, int digits)
{
    for (int i = digits - 1; i >= 0; i--) {
        nt_char(t, "0123456789ABCDEF"[(v >> (4 * i)) & 0xf]);
    }
}

static void nt_endpoint(struct ntext *t, uint32_t ip, uint16_t port)
{
    nt_hex(t, htonl(ip), 8);
    nt_char(t, ':');
    nt_hex(t, port, 4);
}

static void show_dev(struct ntext *t)
{
    nt_str(t, "Inter-|   Receive                                                |  Transmit\n");
    nt_str(t, " face |bytes    packets errs drop fifo frame compressed multicast|"
              "bytes    packets errs drop fifo colls carrier compressed\n");
    const char *zeros6 = "    0    0    0     0          0         0 ";
    nt_str(t, "    lo:");
    nt_num(t, 0, 8);
    nt_num(t, 0, 8);
    nt_str(t, zeros6);
    nt_num(t, 0, 8);
    nt_num(t, 0, 8);
    nt_str(t, "    0    0    0     0       0          0\n");
    if (virtio_net_ready()) {
        nt_str(t, "  eth0:");
        nt_num(t, eth_rx_bytes, 8);
        nt_num(t, eth_rx_packets, 8);
        nt_str(t, zeros6);
        nt_num(t, eth_tx_bytes, 8);
        nt_num(t, eth_tx_packets, 8);
        nt_str(t, "    0    0    0     0       0          0\n");
    }
}

static void route_line(struct ntext *t, uint32_t dst, uint32_t gw, uint32_t flags, uint32_t mask)
{
    nt_str(t, "eth0\t");
    nt_hex(t, htonl(dst), 8);
    nt_char(t, '\t');
    nt_hex(t, htonl(gw), 8);
    nt_char(t, '\t');
    nt_hex(t, flags, 4);
    nt_str(t, "\t0\t0\t0\t");
    nt_hex(t, htonl(mask), 8);
    nt_str(t, "\t0\t0\t0\n");
}

static void show_route(struct ntext *t)
{
    nt_str(t, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
    if (virtio_net_ready() && NET_LOCAL_IP) {
        route_line(t, NET_LOCAL_IP & NET_NETMASK, 0, RTF_UP, NET_NETMASK);
        if (NET_GATEWAY_IP) {
            route_line(t, 0, NET_GATEWAY_IP, RTF_UP | RTF_GATEWAY, 0);
        }
    }
}

static void show_sockets(struct ntext *t, int type)
{
    nt_str(t, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    int line = 0;
    for (int i = 0; i < net_high_water; i++) {
        const struct net_socket *s = &sockets[i];
        if (!s->in_use || s->type != type || (s->state == SOCK_ST_UNBOUND && type == SOCK_STREAM)) {
            continue;
        }
        int st = type == SOCK_DGRAM ? TCP_CLOSE
                 : s->tcb ? (int)s->tcb->st
                 : s->state == SOCK_ST_LISTENING ? TCP_LISTEN
                 : s->state == SOCK_ST_ESTABLISHED ? TCP_ESTABLISHED
                                                   : TCP_CLOSE;
        uint32_t txq = s->tcb ? s->tcb->s_len : 0;
        uint32_t rxq = type == SOCK_STREAM ? (uint32_t)s->rx_count : (uint32_t)s->udp_count;
        nt_num(t, (uint64_t)line++, 4);
        nt_str(t, ": ");
        nt_endpoint(t, s->local_ip, s->local_port);
        nt_char(t, ' ');
        nt_endpoint(t, s->state == SOCK_ST_LISTENING ? 0 : s->peer_ip, s->state == SOCK_ST_LISTENING ? 0 : s->peer_port);
        nt_char(t, ' ');
        nt_hex(t, (uint64_t)st, 2);
        nt_char(t, ' ');
        nt_hex(t, txq, 8);
        nt_char(t, ':');
        nt_hex(t, rxq, 8);
        nt_str(t, " 00:00000000 00000000     0        0 ");
        nt_num(t, (uint64_t)i + 1, 0);
        nt_str(t, " 1 0000000000000000 100 0 0 10 0\n");
    }
}

// Text of /proc/net/<name>, or -ENOENT
ssize_t net_proc_show(const char *name, char *buf, size_t max)
{
    struct ntext t = {.buf = buf, .max = max};
    spin_lock(&net_lock);
    if (strcmp(name, "dev") == 0) {
        show_dev(&t);
    } else if (strcmp(name, "route") == 0) {
        show_route(&t);
    } else if (strcmp(name, "tcp") == 0) {
        show_sockets(&t, SOCK_STREAM);
    } else if (strcmp(name, "udp") == 0) {
        show_sockets(&t, SOCK_DGRAM);
    } else if (strcmp(name, "vos_loss") == 0) {
        nt_num(&t, net_loss_permille, 0);
        nt_char(&t, '\n');
    } else {
        spin_unlock(&net_lock);
        return -ENOENT;
    }
    spin_unlock(&net_lock);
    return (ssize_t)t.len;
}

// ===== Packet sockets (AF_PACKET, SOCK_DGRAM): what DHCP clients use before they have an address =====

#define ETH_P_ALL         0x0003
#define PACKET_QUEUE_MAX  16
#define PACKET_MAX        1500

struct sockaddr_ll {
    uint16_t family;
    uint16_t protocol; // Network byte order
    int32_t ifindex;
    uint16_t hatype;
    uint8_t pkttype;
    uint8_t halen;
    uint8_t addr[8];
};

struct packet_frame {
    uint16_t len;
    uint16_t proto;
    uint8_t pkttype;
    uint8_t src[6];
    uint8_t data[PACKET_MAX];
};

struct packet_socket {
    struct socket base;
    struct packet_socket *next;
    uint16_t proto; // Host byte order; 0 receives nothing
    struct packet_frame q[PACKET_QUEUE_MAX];
    int head, count;
};

static const struct socket_ops packet_ops;

static void packet_deliver_locked(const struct eth_hdr *eth, const uint8_t *payload, size_t len)
{
    uint16_t proto = ntohs(eth->ethertype);
    bool broadcast = (eth->dst[0] & eth->dst[1] & eth->dst[2] & eth->dst[3] & eth->dst[4] & eth->dst[5]) == 0xff;
    for (struct packet_socket *p = packet_sockets; p; p = p->next) {
        if ((p->proto != proto && p->proto != ETH_P_ALL) || p->count == PACKET_QUEUE_MAX || len > PACKET_MAX) {
            continue;
        }
        struct packet_frame *f = &p->q[(p->head + p->count++) % PACKET_QUEUE_MAX];
        f->len = (uint16_t)len;
        f->proto = proto;
        f->pkttype = broadcast ? 1 : 0; // PACKET_BROADCAST or PACKET_HOST
        memcpy(f->src, eth->src, 6);
        memcpy(f->data, payload, len);
        proc_wakeup_io(p);
    }
}

static int packet_bind(struct socket *so, const struct socket_addr *addr)
{
    struct packet_socket *p = (struct packet_socket *)so;
    const struct sockaddr_ll *ll = (const struct sockaddr_ll *)addr->raw;
    if (addr->len < sizeof(*ll) || ll->family != AF_PACKET) {
        return -EINVAL;
    }
    if (ll->ifindex != 0 && ll->ifindex != 2) {
        return -ENODEV;
    }
    spin_lock(&net_lock);
    if (ll->protocol) {
        p->proto = ntohs(ll->protocol);
    }
    spin_unlock(&net_lock);
    return 0;
}

static ssize_t packet_send(struct socket *so, const void *buf, size_t len, struct socket_msg *m)
{
    struct packet_socket *p = (struct packet_socket *)so;
    const struct sockaddr_ll *ll = (const struct sockaddr_ll *)m->addr.raw;
    if (m->addr.len < sizeof(*ll) || ll->family != AF_PACKET || ll->halen != 6) {
        return -EDESTADDRREQ;
    }
    if (len > PACKET_MAX) {
        return -EMSGSIZE;
    }
    if (!virtio_net_ready()) {
        return -ENETDOWN;
    }
    uint8_t frame[VIRTIO_NET_MTU];
    struct eth_hdr *eth = (struct eth_hdr *)frame;
    memcpy(eth->dst, ll->addr, 6);
    memcpy(eth->src, local_mac, 6);
    eth->ethertype = ll->protocol ? ll->protocol : htons(p->proto);
    memcpy(frame + sizeof(*eth), buf, len);
    return net_xmit(frame, sizeof(*eth) + len) < 0 ? -EIO : (ssize_t)len;
}

static ssize_t packet_recv(struct socket *so, void *buf, size_t len, struct socket_msg *m)
{
    struct packet_socket *p = (struct packet_socket *)so;
    spin_lock(&net_lock);
    while (p->count == 0) {
        int err = socket_wait(p, &net_lock, m->flags, m->deadline);
        if (err != 0) {
            spin_unlock(&net_lock);
            return err;
        }
    }
    struct packet_frame *f = &p->q[p->head];
    size_t n = f->len < len ? f->len : len;
    memcpy(buf, f->data, n);
    if (n < f->len) {
        m->out_flags |= MSG_TRUNC;
        n = (m->flags & MSG_TRUNC) ? f->len : n;
    }
    struct sockaddr_ll *ll = (struct sockaddr_ll *)m->addr.raw;
    memset(&m->addr, 0, sizeof(m->addr));
    m->addr.len = sizeof(*ll);
    ll->family = AF_PACKET;
    ll->protocol = htons(f->proto);
    ll->ifindex = 2;
    ll->hatype = ARPHRD_ETHER;
    ll->pkttype = f->pkttype;
    ll->halen = 6;
    memcpy(ll->addr, f->src, 6);
    if (!(m->flags & MSG_PEEK)) {
        p->head = (p->head + 1) % PACKET_QUEUE_MAX;
        p->count--;
    }
    spin_unlock(&net_lock);
    return (ssize_t)n;
}

static int packet_getname(struct socket *so, struct socket_addr *addr, bool peer)
{
    struct packet_socket *p = (struct packet_socket *)so;
    if (peer) {
        return -ENOTCONN;
    }
    struct sockaddr_ll *ll = (struct sockaddr_ll *)addr->raw;
    memset(addr, 0, sizeof(*addr));
    addr->len = sizeof(*ll);
    ll->family = AF_PACKET;
    ll->protocol = htons(p->proto);
    ll->ifindex = 2;
    ll->hatype = ARPHRD_ETHER;
    ll->halen = 6;
    memcpy(ll->addr, local_mac, 6);
    return 0;
}

static int packet_unsupported(struct socket *so)
{
    (void)so;
    return -EOPNOTSUPP;
}

static int packet_listen(struct socket *so, int backlog)
{
    (void)backlog;
    return packet_unsupported(so);
}

static int packet_accept(struct socket *so, int flags, uint64_t deadline, struct vnode **out)
{
    (void)flags, (void)deadline, (void)out;
    return packet_unsupported(so);
}

static int packet_connect(struct socket *so, const struct socket_addr *addr, int flags, uint64_t deadline)
{
    (void)addr, (void)flags, (void)deadline;
    return packet_unsupported(so);
}

static int packet_shutdown(struct socket *so, int how)
{
    (void)how;
    return packet_unsupported(so);
}

static bool packet_is_listening(struct socket *so)
{
    (void)so;
    return false;
}

static const struct socket_ops packet_ops = {
    .bind = packet_bind,
    .listen = packet_listen,
    .accept = packet_accept,
    .connect = packet_connect,
    .getname = packet_getname,
    .shutdown = packet_shutdown,
    .is_listening = packet_is_listening,
    .send = packet_send,
    .recv = packet_recv,
};

static void packet_release(struct vnode *vn)
{
    struct packet_socket *p = (struct packet_socket *)vn->priv;
    spin_lock(&net_lock);
    for (struct packet_socket **pp = &packet_sockets; *pp; pp = &(*pp)->next) {
        if (*pp == p) {
            *pp = p->next;
            break;
        }
    }
    spin_unlock(&net_lock);
    kfree(p);
    kfree(vn);
}

static short packet_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct packet_socket *p = (struct packet_socket *)vn->priv;
    poll_register(p);
    spin_lock(&net_lock);
    short revents = (short)((p->count > 0 ? POLLIN : 0) | POLLOUT);
    spin_unlock(&net_lock);
    return (short)(revents & events);
}

static int packet_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    struct packet_socket *p = (struct packet_socket *)vn->priv;
    if (req == FIONREAD) {
        spin_lock(&net_lock);
        int32_t n = p->count > 0 ? p->q[p->head].len : 0;
        spin_unlock(&net_lock);
        return socket_int_to_user(arg_va, n);
    }
    return net_if_ioctl(req, arg_va);
}

static const struct vnode_ops packet_vnode_ops = {
    .release = packet_release,
    .poll = packet_poll,
    .ioctl = packet_ioctl,
};

// AF_INET SOCK_RAW: enough for the interface ioctls that tools issue on one; it carries no data.
int net_raw_create(int protocol, struct vnode **out)
{
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    struct packet_socket *p = (struct packet_socket *)kzalloc(sizeof(*p));
    socket_init(&p->base, &packet_ops, AF_INET, 3, protocol);
    spin_lock(&net_lock);
    p->next = packet_sockets;
    packet_sockets = p;
    spin_unlock(&net_lock);
    *out = socket_vnode(&p->base, &packet_vnode_ops);
    return 0;
}

int net_packet_create(int type, int protocol, struct vnode **out)
{
    if (type != SOCK_DGRAM) {
        return -ESOCKTNOSUPPORT;
    }
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    struct packet_socket *p = (struct packet_socket *)kzalloc(sizeof(*p));
    socket_init(&p->base, &packet_ops, AF_PACKET, type, protocol);
    p->proto = ntohs((uint16_t)protocol);
    spin_lock(&net_lock);
    p->next = packet_sockets;
    packet_sockets = p;
    spin_unlock(&net_lock);
    *out = socket_vnode(&p->base, &packet_vnode_ops);
    return 0;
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
            if (i + 1 > net_high_water) {
                net_high_water = i + 1;
            }
            return i;
        }
    }
    // Full: reuse a connection in TIME_WAIT, as Linux does when its buckets run out.
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        if (sockets[i].orphan && sockets[i].tcb && sockets[i].tcb->st == TCP_TIME_WAIT) {
            drop_socket_locked(&sockets[i]);
            return alloc_socket_locked(type);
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
        for (int i = 0; i < net_high_water; i++) {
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
    if (s->accept_q) {
        kfree(s->accept_q);
    }
    struct udp_dgram *dg = s->udp_head;
    while (dg) {
        struct udp_dgram *next = dg->next;
        kfree(dg);
        dg = next;
    }
    tcb_free(s->tcb);
    memset(s, 0, sizeof(*s));
    s->peer_idx = -1;
    if (idx + 1 == net_high_water) {
        while (net_high_water > 0 && !sockets[net_high_water - 1].in_use) {
            net_high_water--;
        }
    }
}

// Connect `s` to the loopback listener `srv`, which has room in its backlog.
static int loopback_establish_locked(struct net_socket *s, struct net_socket *srv, uint32_t dst_ip_h)
{
    int child_idx = alloc_socket_locked(SOCK_STREAM);
    if (child_idx < 0) {
        return -ENOMEM;
    }
    int idx = (int)(s - sockets);
    struct net_socket *child = &sockets[child_idx];
    child->state = SOCK_ST_ESTABLISHED;
    child->is_loopback = true;
    child->local_ip = dst_ip_h ? dst_ip_h : NET_LOOPBACK;
    child->local_port = srv->local_port;
    child->peer_ip = NET_LOOPBACK;
    child->peer_port = s->local_port;
    child->peer_idx = idx;

    tcb_free(s->tcb);
    s->tcb = NULL;
    s->state = SOCK_ST_ESTABLISHED;
    s->is_loopback = true;
    s->local_ip = NET_LOOPBACK;
    s->peer_ip = child->local_ip;
    s->peer_idx = child_idx;
    s->order = 0;

    srv->accept_q[srv->accept_tail] = child_idx;
    srv->accept_tail = (srv->accept_tail + 1) % srv->accept_cap;
    srv->accept_count++;
    proc_wakeup_io(srv);
    return 0;
}

// A non-blocking loopback connect() to a full backlog waits in SYN_SENT, as a SYN would be sent
// again on a real network; it is let in, oldest first, when the listener has room.
static void loopback_admit_locked(struct net_socket *srv)
{
    while (srv->state == SOCK_ST_LISTENING && srv->accept_q && srv->accept_count < srv->accept_backlog) {
        struct net_socket *next = NULL;
        for (int i = 0; i < net_high_water; i++) {
            struct net_socket *o = &sockets[i];
            if (o->in_use && o->is_loopback && o->order && o->state == SOCK_ST_SYN_SENT && o->peer_port == srv->local_port &&
                listener_takes(srv, o->peer_ip) && (!next || o->order < next->order)) {
                next = o;
            }
        }
        if (!next) {
            return;
        }
        if (loopback_establish_locked(next, srv, next->peer_ip) != 0) {
            next->order = 0;
            next->state = SOCK_ST_CLOSED;
            next->connect_failed = true;
            next->base.error = ENOMEM;
        }
        proc_wakeup_io(next);
    }
}

// `listener` is closing: the non-blocking loopback connects waiting for its port are refused,
// unless another socket listens there too.
static void loopback_refuse_locked(const struct net_socket *listener)
{
    for (int i = 0; i < net_high_water; i++) {
        const struct net_socket *o = &sockets[i];
        if (o != listener && o->in_use && o->type == SOCK_STREAM && o->state == SOCK_ST_LISTENING &&
            o->local_port == listener->local_port) {
            return;
        }
    }
    for (int i = 0; i < net_high_water; i++) {
        struct net_socket *o = &sockets[i];
        if (o->in_use && o->is_loopback && o->order && o->state == SOCK_ST_SYN_SENT && o->peer_port == listener->local_port) {
            o->order = 0;
            o->state = SOCK_ST_CLOSED;
            o->connect_failed = true;
            o->base.error = ECONNREFUSED;
            proc_wakeup_io(o);
        }
    }
}

// Connections that a closing listener never accepted, finished or still in the handshake, go
// with it. Their peers are not told; they time out.
static void drop_unaccepted_locked(struct net_socket *listener)
{
    int idx = (int)(listener - sockets);
    loopback_refuse_locked(listener);
    for (; listener->accept_count > 0 && listener->accept_q; listener->accept_count--) {
        drop_socket_locked(&sockets[listener->accept_q[listener->accept_head]]);
        listener->accept_head = (listener->accept_head + 1) % listener->accept_cap;
    }
    for (int i = 0; i < net_high_water; i++) {
        if (sockets[i].in_use && sockets[i].state == SOCK_ST_SYN_RCVD && sockets[i].listener_idx == idx) {
            drop_socket_locked(&sockets[i]);
        }
    }
    proc_wakeup_io(listener);
}

static void sock_vnode_release(struct vnode *vn)
{
    int idx = (int)((struct net_socket *)vn->priv - sockets);
    struct txq q;
    txq_init(&q);

    spin_lock(&net_lock);
    if (idx >= 0 && idx < NET_MAX_SOCKETS && sockets[idx].in_use) {
        struct net_socket *s = &sockets[idx];
        struct tcb *t = s->tcb;
        bool lingering = s->base.linger[0] != 0;
        if (s->state == SOCK_ST_LISTENING) {
            drop_unaccepted_locked(s);
        }
        if (!t || t->st == TCP_CLOSE || t->st == TCP_SYN_SENT) {
            drop_socket_locked(s);
        } else if ((lingering && s->base.linger[1] == 0) || s->rx_count > 0) {
            // An abortive close: SO_LINGER with no time, or unread data (RFC 2525)
            tcp_send_reset(&q, s->local_port, s->peer_ip, s->peer_port, t->snd_nxt, t->rcv_nxt, true);
            drop_socket_locked(s);
        } else {
            // The connection finishes on its own: queued data, our FIN, then TIME_WAIT.
            s->orphan = true;
            tcp_close_send_locked(s, &q);
            if (t->st == TCP_FIN_WAIT2) {
                tcp_set_close(t, monotonic_ns() + TCP_FIN_TIMEOUT);
            }
            if (lingering && proc_current()->pid != 0) {
                // SO_LINGER with a time: close() waits until the peer has everything.
                uint64_t deadline = monotonic_ns() + (uint64_t)s->base.linger[1] * 1000 * NSEC_PER_MSEC;
                while (s->in_use && s->tcb == t && t->st != TCP_CLOSE && t->snd_una != t->snd_max) {
                    spin_unlock(&net_lock);
                    txq_flush(&q);
                    spin_lock(&net_lock);
                    if (proc_sleep(s, &net_lock, deadline, true) != 0) {
                        break;
                    }
                }
            }
        }
    }
    spin_unlock(&net_lock);
    txq_flush(&q);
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
        for (int i = 0; i < net_high_water; i++) {
            const struct net_socket *o = &sockets[i];
            bool connection = o->state == SOCK_ST_ESTABLISHED || o->state == SOCK_ST_SYN_RCVD ||
                              o->state == SOCK_ST_SYN_SENT;
            // A connection, even one in TIME_WAIT, keeps its port from a new socket that lacks
            // SO_REUSEADDR.
            if (i != idx && o->in_use && o->type == s->type && o->local_port == port &&
                (!connection || (s->type == SOCK_STREAM && !socket_reuseaddr(&s->base) && !o->is_loopback))) {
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
    spin_lock(&net_lock);
    struct net_socket *s = (struct net_socket *)so;
    if (s->type != SOCK_STREAM) {
        spin_unlock(&net_lock);
        return -EOPNOTSUPP;
    }
    if (!s->accept_q) {
        spin_unlock(&net_lock);
        int *q = (int *)kmalloc(sizeof(int) * NET_ACCEPT_MAX);
        if (!q) {
            return -ENOMEM;
        }
        spin_lock(&net_lock);
        if (s->accept_q) {
            spin_unlock(&net_lock);
            kfree(q);
            spin_lock(&net_lock);
        } else {
            s->accept_q = q;
            s->accept_cap = NET_ACCEPT_MAX;
        }
    }
    int cap = backlog <= 0 ? 1 : (backlog > NET_ACCEPT_MAX ? NET_ACCEPT_MAX : backlog);
    s->accept_backlog = cap;
    if (s->local_port == 0) {
        s->local_port = alloc_ephemeral_port_locked();
    }
    s->state = SOCK_ST_LISTENING;
    loopback_admit_locked(s); // A larger backlog may have room for waiting connects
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
        } else if (s->accept_count > 0 && s->accept_q) {
            child_idx = s->accept_q[s->accept_head];
            s->accept_head = (s->accept_head + 1) % s->accept_cap;
            s->accept_count--;
            proc_wakeup_io(s); // Loopback connect() may be waiting for room in the backlog
            loopback_admit_locked(s);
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
        err = net_wait_locked(s, deadline);
        if (err == -ETIMEDOUT && deadline && monotonic_ns() >= deadline) {
            err = -EINPROGRESS; // SO_SNDTIMEO ran out; the connection goes on
        } else if (err == -ETIMEDOUT) {
            err = 0;
        } else if (err != 0) {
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
        for (;;) {
            int srv_idx = -1;
            for (int i = 0; i < net_high_water; i++) {
                if (sockets[i].in_use && sockets[i].type == SOCK_STREAM &&
                    sockets[i].state == SOCK_ST_LISTENING &&
                    sockets[i].local_port == dst_port && listener_takes(&sockets[i], dst_ip_h)) {
                    srv_idx = i;
                    break;
                }
            }
            if (srv_idx < 0) {
                spin_unlock(&net_lock);
                return -ECONNREFUSED;
            }
            struct net_socket *srv = &sockets[srv_idx];
            if (srv->accept_q && srv->accept_count < srv->accept_backlog) {
                int err = loopback_establish_locked(s, srv, dst_ip_h);
                spin_unlock(&net_lock);
                return err;
            }
            if (flags & MSG_DONTWAIT) {
                // In progress: poll() reports POLLOUT once accept() makes room or the listener goes
                tcb_free(s->tcb);
                s->tcb = NULL;
                s->is_loopback = true;
                s->local_ip = NET_LOOPBACK;
                s->state = SOCK_ST_SYN_SENT;
                s->order = ++order_next;
                spin_unlock(&net_lock);
                return -EINPROGRESS;
            }
            int werr = socket_wait(srv, &net_lock, flags, deadline);
            if (werr != 0) {
                spin_unlock(&net_lock);
                return werr;
            }
        }
    }

    // External TCP active open via VirtIO-net
    s->is_loopback = false;
    s->order = 0;
    s->local_ip = NET_LOCAL_IP;
    s->state = SOCK_ST_SYN_SENT;
    tcb_free(s->tcb);
    struct tcb *t = s->tcb = tcb_new();
    t->st = TCP_SYN_SENT;
    struct txq q;
    txq_init(&q);
    tcp_emit_locked(s, &q, t->iss, TCP_FLAG_SYN, 0);
    tcp_set_rtx(t, monotonic_ns() + t->rto);
    spin_unlock(&net_lock);
    txq_flush(&q);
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

        uint8_t *udp_buf = (uint8_t *)kmalloc(sizeof(struct udp_hdr) + len);
        if (!udp_buf) {
            return -ENOMEM;
        }
        struct udp_hdr *uh = (struct udp_hdr *)udp_buf;
        uh->src_port = htons(src_port);
        uh->dst_port = htons(dst_port);
        uh->len = htons((uint16_t)(sizeof(struct udp_hdr) + len));
        uh->csum = 0;
        memcpy(udp_buf + sizeof(struct udp_hdr), buf, len);
        uh->csum = htons(tcp_udp_checksum(NET_LOCAL_IP, dst_ip, IP_PROTO_UDP,
                                          udp_buf, sizeof(struct udp_hdr) + len));
        int err = send_ipv4_packet(dst_ip, IP_PROTO_UDP, udp_buf, sizeof(struct udp_hdr) + len);
        kfree(udp_buf);
        return err < 0 ? -EIO : (ssize_t)len;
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

    // External: queue the data in the send buffer, which the peer's ACKs drain.
    size_t sent = 0;
    ssize_t err = 0;
    struct txq q;
    txq_init(&q);
    while (sent < len) {
        struct tcb *t = s->tcb;
        if (!t || t->st == TCP_CLOSE) {
            int e = __atomic_exchange_n(&s->base.error, 0, __ATOMIC_RELAXED);
            err = e ? -e : -EPIPE;
            break;
        }
        if (t->fin_queued) {
            err = -EPIPE;
            break;
        }
        uint32_t space = TCP_SND_SIZE - t->s_len;
        if (space == 0) {
            err = socket_wait(s, &net_lock, m->flags, m->deadline);
            if (err != 0) {
                break;
            }
            continue;
        }
        if (!t->sbuf) {
            t->sbuf = (uint8_t *)kmalloc(TCP_SND_SIZE);
        }
        uint32_t n = len - sent < space ? (uint32_t)(len - sent) : space;
        uint32_t at = (t->s_head + t->s_len) % TCP_SND_SIZE;
        uint32_t first = TCP_SND_SIZE - at < n ? TCP_SND_SIZE - at : n;
        memcpy(t->sbuf + at, (const uint8_t *)buf + sent, first);
        memcpy(t->sbuf, (const uint8_t *)buf + sent + first, n - first);
        t->s_len += n;
        sent += n;
        tcp_output_locked(s, &q);
        spin_unlock(&net_lock);
        txq_flush(&q);
        spin_lock(&net_lock);
    }
    spin_unlock(&net_lock);
    txq_flush(&q);
    return sent > 0 ? (ssize_t)sent : err;
}

static ssize_t net_recv(struct socket *so, void *buf, size_t len, struct socket_msg *m)
{
    struct net_socket *s = (struct net_socket *)so;
    bool peek = (m->flags & MSG_PEEK) != 0;

    spin_lock(&net_lock);
    for (;;) {
        if (s->type == SOCK_DGRAM) {
            if (s->udp_count > 0 && s->udp_head) {
                struct udp_dgram *dg = s->udp_head;
                size_t copy_len = (dg->len < len) ? dg->len : len;
                if (copy_len > 0) {
                    memcpy(buf, dg->data, copy_len);
                }
                if (copy_len < dg->len) {
                    m->out_flags |= MSG_TRUNC;
                    copy_len = (m->flags & MSG_TRUNC) ? dg->len : copy_len;
                }
                set_addr(&m->addr, dg->src_ip, dg->src_port);
                if (!peek) {
                    s->udp_head = dg->next;
                    if (!s->udp_head) {
                        s->udp_tail = NULL;
                    }
                    s->udp_bytes -= sizeof(*dg) + dg->len;
                    s->udp_count--;
                    spin_unlock(&net_lock);
                    kfree(dg);
                    return (ssize_t)copy_len;
                }
                spin_unlock(&net_lock);
                return (ssize_t)copy_len;
            }
        } else {
            if (s->rx_count > 0 && s->rx_buf) {
                size_t copy_len = (s->rx_count < len) ? s->rx_count : len;
                size_t first = NET_TCP_RX_SIZE - s->rx_head < copy_len ? NET_TCP_RX_SIZE - s->rx_head : copy_len;
                memcpy(buf, s->rx_buf + s->rx_head, first);
                memcpy((uint8_t *)buf + first, s->rx_buf, copy_len - first);
                bool window_was_full = s->rx_count > NET_TCP_RX_SIZE / 2;
                if (!peek) {
                    s->rx_head = (s->rx_head + copy_len) % NET_TCP_RX_SIZE;
                    s->rx_count -= copy_len;
                    proc_wakeup_io(s); // A loopback peer may be waiting for space
                    if (s->is_loopback && s->peer_idx >= 0) {
                        proc_wakeup_io(&sockets[s->peer_idx]);
                    }
                }
                set_addr(&m->addr, s->peer_ip, s->peer_port);
                struct txq q;
                txq_init(&q);
                if (s->tcb && window_was_full && !peek && s->tcb->st != TCP_CLOSE) {
                    s->tcb->ack_now = true; // Reopen the window
                    tcp_output_locked(s, &q);
                }
                spin_unlock(&net_lock);
                txq_flush(&q);
                return (ssize_t)copy_len;
            }
            if (s->state != SOCK_ST_ESTABLISHED && s->state != SOCK_ST_CLOSED) {
                spin_unlock(&net_lock);
                return -ENOTCONN;
            }
            if (s->peer_closed || s->state == SOCK_ST_CLOSED) {
                int e = s->state == SOCK_ST_CLOSED ? __atomic_exchange_n(&s->base.error, 0, __ATOMIC_RELAXED) : 0;
                spin_unlock(&net_lock);
                return -e; // A reset, or EOF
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
    struct txq q;
    txq_init(&q);
    if (send_fin) {
        s->tx_closed = true;
        if (s->is_loopback && s->peer_idx >= 0) {
            sockets[s->peer_idx].peer_closed = true;
            proc_wakeup_io(&sockets[s->peer_idx]);
        } else if (s->tcb && s->tcb->st != TCP_CLOSE) {
            tcp_close_send_locked(s, &q);
        }
    }
    proc_wakeup_io(s);
    spin_unlock(&net_lock);
    txq_flush(&q);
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
        return net_if_ioctl(req, arg_va);
    }
    struct net_socket *s = (struct net_socket *)vn->priv;
    spin_lock(&net_lock);
    size_t n = s->type == SOCK_STREAM ? s->rx_count : (s->udp_head ? s->udp_head->len : 0);
    spin_unlock(&net_lock);
    return socket_int_to_user(arg_va, (int32_t)n);
}

static short sock_vnode_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    spin_lock(&net_lock);
    struct net_socket *s = (struct net_socket *)vn->priv;
    poll_register(s); // Data, connections, state changes, and room from a loopback peer wake it
    if (s->is_loopback && s->peer_idx >= 0) {
        poll_register(&sockets[s->peer_idx]);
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
        if (s->state == SOCK_ST_ESTABLISHED && s->tcb) {
            const struct tcb *t = s->tcb;
            if ((t->st == TCP_ESTABLISHED || t->st == TCP_CLOSE_WAIT) && !t->fin_queued && t->s_len < TCP_SND_SIZE) {
                revents |= POLLOUT;
            }
        } else if (s->state == SOCK_ST_ESTABLISHED &&
                   (!s->is_loopback || s->peer_idx < 0 || sockets[s->peer_idx].rx_count < NET_TCP_RX_SIZE)) {
            revents |= POLLOUT;
        }
    }
    spin_unlock(&net_lock);
    return (short)(revents & (events | POLLHUP | POLLERR));
}
