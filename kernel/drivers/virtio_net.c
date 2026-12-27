// FILE: kernel/drivers/virtio_net.c
// VirtIO-net MMIO driver supporting Modern (v2) and Legacy (v1) transports

#include "virtio_net.h"
#include "virtio_mmio.h"
#include "kernel.h"
#include "mm.h"
#include "smp.h"

#define VIRTIO_MMIO_SLOT_BASE   MMIO_VA(PLAT_VIRTIO_BASE)
#define VIRTIO_MMIO_SLOT_STRIDE PLAT_VIRTIO_STRIDE
#define VIRTIO_MMIO_SLOT_COUNT PLAT_VIRTIO_SLOTS

#define VIRTIO_MMIO_MAGIC       0x74726976U // "virt"
#define VIRTIO_DEV_NET          1U

#define REG_MAGIC_VALUE       0x000
#define REG_VERSION           0x004
#define REG_DEVICE_ID         0x008
#define REG_DEVICE_FEATURES   0x010
#define REG_DRIVER_FEATURES   0x020
#define REG_GUEST_PAGE_SIZE   0x028
#define REG_QUEUE_SEL         0x030
#define REG_QUEUE_NUM_MAX     0x034
#define REG_QUEUE_NUM         0x038
#define REG_QUEUE_ALIGN       0x03c
#define REG_QUEUE_PFN         0x040
#define REG_QUEUE_READY       0x044
#define REG_QUEUE_NOTIFY      0x050
#define REG_INTERRUPT_STATUS  0x060
#define REG_INTERRUPT_ACK     0x064
#define REG_STATUS            0x070
#define REG_QUEUE_DESC_LOW    0x080
#define REG_QUEUE_DESC_HIGH   0x084
#define REG_QUEUE_DRIVER_LOW  0x090
#define REG_QUEUE_DRIVER_HIGH 0x094
#define REG_QUEUE_DEVICE_LOW  0x0a0
#define REG_QUEUE_DEVICE_HIGH 0x0a4
#define REG_CONFIG            0x100

#define STATUS_ACK         1U
#define STATUS_DRIVER      2U
#define STATUS_DRIVER_OK   4U
#define STATUS_FEATURES_OK 8U

#define VIRTIO_NET_F_MAC   (1U << 5)

#define VIRTQ_DESC_F_NEXT  1U
#define VIRTQ_DESC_F_WRITE 2U

#define NET_VQ_SIZE  64U
#define NET_BUF_SIZE 2048U

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[NET_VQ_SIZE];
    uint16_t used_event;
} __attribute__((packed));

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[NET_VQ_SIZE];
    uint16_t avail_event;
} __attribute__((packed));

struct virtio_net_hdr {
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers; // Present in Modern v2 (12 bytes); Legacy v1 uses 10 bytes
} __attribute__((packed));

struct net_vq {
    struct virtq_desc *desc;
    struct virtq_avail *avail;
    volatile struct virtq_used *used;
    uint16_t last_used_idx;
};

static uintptr_t net_base = 0;
static size_t net_hdr_len = 12;
static bool net_is_ready = false;
static uint8_t net_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static struct spinlock net_dev_lock = SPINLOCK_INIT("virtio_net");

static struct net_vq rx_vq;
static struct net_vq tx_vq;
static uint8_t *rx_bufs[NET_VQ_SIZE];
static uint8_t tx_bufs[NET_VQ_SIZE][NET_BUF_SIZE] __attribute__((aligned(16)));
static bool tx_in_flight[NET_VQ_SIZE];
static uint16_t tx_inflight_count = 0;
static uint16_t tx_next_slot = 0;
static uint16_t rx_pending_notify = 0;

static inline uint32_t mmio_read32(uintptr_t base, uint32_t off)
{
    return *(volatile uint32_t *)(base + off);
}

static inline void mmio_write32(uintptr_t base, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(base + off) = val;
}

static inline uint8_t mmio_read8(uintptr_t base, uint32_t off)
{
    return *(volatile uint8_t *)(base + off);
}

static inline void mb(void)
{
    arch_io_mb();
}

static bool setup_vq(uintptr_t base, uint32_t version, uint32_t qidx, struct net_vq *vq)
{
    mmio_write32(base, REG_QUEUE_SEL, qidx);
    uint32_t max_q = mmio_read32(base, REG_QUEUE_NUM_MAX);
    if (max_q < NET_VQ_SIZE) {
        return false;
    }
    mmio_write32(base, REG_QUEUE_NUM, NET_VQ_SIZE);

    paddr_t vq_mem = alloc_pages(2);
    vq->desc = (struct virtq_desc *)(uintptr_t)vq_mem;
    vq->avail = (struct virtq_avail *)(uintptr_t)(vq_mem + NET_VQ_SIZE * sizeof(struct virtq_desc));
    vq->used = (volatile struct virtq_used *)(uintptr_t)(vq_mem + PAGE_SIZE);
    vq->last_used_idx = 0;

    if (version == 2) {
        uint64_t desc_pa = (uint64_t)(uintptr_t)vq->desc;
        uint64_t avail_pa = (uint64_t)(uintptr_t)vq->avail;
        uint64_t used_pa = (uint64_t)(uintptr_t)vq->used;
        mmio_write32(base, REG_QUEUE_DESC_LOW, (uint32_t)desc_pa);
        mmio_write32(base, REG_QUEUE_DESC_HIGH, (uint32_t)(desc_pa >> 32));
        mmio_write32(base, REG_QUEUE_DRIVER_LOW, (uint32_t)avail_pa);
        mmio_write32(base, REG_QUEUE_DRIVER_HIGH, (uint32_t)(avail_pa >> 32));
        mmio_write32(base, REG_QUEUE_DEVICE_LOW, (uint32_t)used_pa);
        mmio_write32(base, REG_QUEUE_DEVICE_HIGH, (uint32_t)(used_pa >> 32));
        mmio_write32(base, REG_QUEUE_READY, 1);
    } else {
        mmio_write32(base, REG_QUEUE_ALIGN, PAGE_SIZE);
        mmio_write32(base, REG_QUEUE_PFN, (uint32_t)(vq_mem >> PAGE_SHIFT));
    }
    return true;
}

bool virtio_net_init(void)
{
    for (int i = 0; i < VIRTIO_MMIO_SLOT_COUNT; i++) {
        uintptr_t base = VIRTIO_MMIO_SLOT_BASE + (uintptr_t)i * VIRTIO_MMIO_SLOT_STRIDE;
        if (mmio_read32(base, REG_MAGIC_VALUE) != VIRTIO_MMIO_MAGIC) {
            continue;
        }
        uint32_t version = mmio_read32(base, REG_VERSION);
        uint32_t dev_id = mmio_read32(base, REG_DEVICE_ID);
        if (dev_id != VIRTIO_DEV_NET || (version != 1 && version != 2)) {
            continue;
        }
        virtio_mmio_claim(i);

        mmio_write32(base, REG_STATUS, 0);
        mb();

        uint32_t status = STATUS_ACK | STATUS_DRIVER;
        mmio_write32(base, REG_STATUS, status);

        uint32_t features = mmio_read32(base, REG_DEVICE_FEATURES);
        uint32_t accepted = features & VIRTIO_NET_F_MAC;
        mmio_write32(base, REG_DRIVER_FEATURES, accepted);

        if (version == 2) {
            status |= STATUS_FEATURES_OK;
            mmio_write32(base, REG_STATUS, status);
            if (!(mmio_read32(base, REG_STATUS) & STATUS_FEATURES_OK)) {
                continue;
            }
        } else {
            mmio_write32(base, REG_GUEST_PAGE_SIZE, PAGE_SIZE);
        }

        if (!setup_vq(base, version, 0, &rx_vq) ||
            !setup_vq(base, version, 1, &tx_vq)) {
            continue;
        }

        // Pre-populate RX queue with DMA buffers.
        for (uint16_t d = 0; d < NET_VQ_SIZE; d++) {
            rx_bufs[d] = (uint8_t *)(uintptr_t)alloc_page();
            rx_vq.desc[d].addr = (uint64_t)(uintptr_t)rx_bufs[d];
            rx_vq.desc[d].len = NET_BUF_SIZE;
            rx_vq.desc[d].flags = VIRTQ_DESC_F_WRITE;
            rx_vq.desc[d].next = 0;
            rx_vq.avail->ring[d] = d;
        }
        mb();
        rx_vq.avail->idx = NET_VQ_SIZE;
        mb();

        status |= STATUS_DRIVER_OK;
        mmio_write32(base, REG_STATUS, status);
        mb();

        if (accepted & VIRTIO_NET_F_MAC) {
            for (int m = 0; m < 6; m++) {
                net_mac[m] = mmio_read8(base, REG_CONFIG + (uint32_t)m);
            }
        }

        mmio_write32(base, REG_QUEUE_NOTIFY, 0);

        tx_vq.avail->flags = 1; // VIRTQ_AVAIL_F_NO_INTERRUPT: transmit completion is polled
        arch_irq_enable_line(IRQ_VIRTIO0 + (uint32_t)i);
        net_base = base;
        net_hdr_len = (version == 2) ? 12 : 10;
        net_is_ready = true;
        return true;
    }

    return false;
}

void virtio_net_ack_irq(void)
{
    if (net_is_ready) {
        mmio_write32(net_base, REG_INTERRUPT_ACK, mmio_read32(net_base, REG_INTERRUPT_STATUS));
    }
}

bool virtio_net_ready(void)
{
    return net_is_ready;
}

void virtio_net_get_mac(uint8_t out_mac[6])
{
    memcpy(out_mac, net_mac, 6);
}

int virtio_net_send(const void *eth_frame, size_t len)
{
    if (!net_is_ready || !eth_frame || len == 0 || len + net_hdr_len > NET_BUF_SIZE) {
        return -1;
    }

    spin_lock(&net_dev_lock);
    // Reap any completed TX descriptors first.
    arch_mb();
    while (tx_vq.used->idx != tx_vq.last_used_idx) {
        uint16_t uslot = tx_vq.last_used_idx % NET_VQ_SIZE;
        uint32_t did = tx_vq.used->ring[uslot].id;
        tx_vq.last_used_idx++;
        if (did < NET_VQ_SIZE && tx_in_flight[did]) {
            tx_in_flight[did] = false;
            tx_inflight_count--;
        }
    }

    // If every slot is still in flight, wait briefly for the device to finish one.
    while (tx_inflight_count >= NET_VQ_SIZE) {
        arch_mb();
        while (tx_vq.used->idx != tx_vq.last_used_idx) {
            uint16_t uslot = tx_vq.last_used_idx % NET_VQ_SIZE;
            uint32_t did = tx_vq.used->ring[uslot].id;
            tx_vq.last_used_idx++;
            if (did < NET_VQ_SIZE && tx_in_flight[did]) {
                tx_in_flight[did] = false;
                tx_inflight_count--;
            }
        }
        if (tx_inflight_count >= NET_VQ_SIZE) {
            __asm__ __volatile__("" ::: "memory");
        }
    }

    uint16_t slot = tx_next_slot;
    for (uint16_t i = 0; i < NET_VQ_SIZE; i++) {
        uint16_t cand = (uint16_t)((tx_next_slot + i) % NET_VQ_SIZE);
        if (!tx_in_flight[cand]) {
            slot = cand;
            break;
        }
    }
    tx_next_slot = (uint16_t)((slot + 1) % NET_VQ_SIZE);

    uint8_t *buf = tx_bufs[slot];
    memset(buf, 0, net_hdr_len);
    memcpy(buf + net_hdr_len, eth_frame, len);

    tx_vq.desc[slot].addr = (uint64_t)(uintptr_t)buf;
    tx_vq.desc[slot].len = (uint32_t)(net_hdr_len + len);
    tx_vq.desc[slot].flags = 0;
    tx_vq.desc[slot].next = 0;

    tx_vq.avail->ring[tx_vq.avail->idx % NET_VQ_SIZE] = slot;
    arch_mb();
    tx_vq.avail->idx++;
    arch_io_mb();

    tx_in_flight[slot] = true;
    tx_inflight_count++;
    mmio_write32(net_base, REG_QUEUE_NOTIFY, 1);

    spin_unlock(&net_dev_lock);
    return (int)len;
}

int virtio_net_recv(void *out_frame, size_t max_len)
{
    if (!net_is_ready || !out_frame || max_len == 0) {
        return 0;
    }

    spin_lock(&net_dev_lock);
    arch_mb();
    if (rx_vq.used->idx == rx_vq.last_used_idx) {
        if (rx_pending_notify > 0) {
            arch_io_mb();
            mmio_write32(net_base, REG_QUEUE_NOTIFY, 0);
            rx_pending_notify = 0;
        }
        spin_unlock(&net_dev_lock);
        return 0;
    }

    uint16_t slot = rx_vq.last_used_idx % NET_VQ_SIZE;
    uint32_t desc_id = rx_vq.used->ring[slot].id;
    uint32_t total_len = rx_vq.used->ring[slot].len;
    rx_vq.last_used_idx++;

    int copied = 0;
    if (desc_id < NET_VQ_SIZE && total_len > net_hdr_len) {
        size_t payload_len = total_len - net_hdr_len;
        if (payload_len > max_len) {
            payload_len = max_len;
        }
        memcpy(out_frame, rx_bufs[desc_id] + net_hdr_len, payload_len);
        copied = (int)payload_len;
    }

    // Recycle descriptor back to RX avail ring, batching doorbell notifications.
    if (desc_id < NET_VQ_SIZE) {
        rx_vq.avail->ring[rx_vq.avail->idx % NET_VQ_SIZE] = (uint16_t)desc_id;
        arch_mb();
        rx_vq.avail->idx++;
        rx_pending_notify++;
        if (rx_pending_notify >= 8) {
            arch_io_mb();
            mmio_write32(net_base, REG_QUEUE_NOTIFY, 0);
            rx_pending_notify = 0;
        }
    }

    spin_unlock(&net_dev_lock);
    return copied;
}
