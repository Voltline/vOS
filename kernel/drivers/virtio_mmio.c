// FILE: kernel/drivers/virtio_mmio.c
// Shared VirtIO-MMIO transport (see virtio_mmio.h)

#include "virtio_mmio.h"
#include "kernel.h"
#include "mm.h"
#include "smp.h"

#define VIRTIO_MMIO_MAGIC 0x74726976U // "virt"

#define REG_MAGIC_VALUE         0x000
#define REG_VERSION             0x004
#define REG_DEVICE_ID           0x008
#define REG_DEVICE_FEATURES     0x010
#define REG_DEVICE_FEATURES_SEL 0x014
#define REG_DRIVER_FEATURES     0x020
#define REG_DRIVER_FEATURES_SEL 0x024
#define REG_GUEST_PAGE_SIZE     0x028
#define REG_QUEUE_SEL           0x030
#define REG_QUEUE_NUM_MAX       0x034
#define REG_QUEUE_NUM           0x038
#define REG_QUEUE_ALIGN         0x03c
#define REG_QUEUE_PFN           0x040
#define REG_QUEUE_READY         0x044
#define REG_QUEUE_NOTIFY        0x050
#define REG_INTERRUPT_STATUS    0x060
#define REG_INTERRUPT_ACK       0x064
#define REG_STATUS              0x070
#define REG_QUEUE_DESC_LOW      0x080
#define REG_QUEUE_DESC_HIGH     0x084
#define REG_QUEUE_DRIVER_LOW    0x090
#define REG_QUEUE_DRIVER_HIGH   0x094
#define REG_QUEUE_DEVICE_LOW    0x0a0
#define REG_QUEUE_DEVICE_HIGH   0x0a4
#define REG_CONFIG              0x100

#define STATUS_ACK         1U
#define STATUS_DRIVER      2U
#define STATUS_DRIVER_OK   4U
#define STATUS_FEATURES_OK 8U

static inline uint32_t rd(const struct virtio_dev *d, uint32_t off)
{
    return *(volatile uint32_t *)(d->base + off);
}

static inline void wr(const struct virtio_dev *d, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(d->base + off) = v;
}

static bool claimed[PLAT_VIRTIO_SLOTS]; // Slots a kernel driver found

void virtio_mmio_claim(int slot)
{
    if (slot >= 0 && slot < PLAT_VIRTIO_SLOTS) {
        claimed[slot] = true;
    }
}

bool virtio_mmio_claimed(int slot)
{
    return slot >= 0 && slot < PLAT_VIRTIO_SLOTS && claimed[slot];
}

bool virtio_mmio_probe(int slot, struct virtio_dev *out, uint32_t *device_id)
{
    struct virtio_dev d = {MMIO_VA(PLAT_VIRTIO_BASE) + (uintptr_t)slot * PLAT_VIRTIO_STRIDE, 0, slot};
    if (slot < 0 || slot >= PLAT_VIRTIO_SLOTS || rd(&d, REG_MAGIC_VALUE) != VIRTIO_MMIO_MAGIC) {
        return false;
    }
    d.version = rd(&d, REG_VERSION);
    *device_id = rd(&d, REG_DEVICE_ID);
    if (*device_id == 0 || (d.version != 1 && d.version != 2)) {
        return false;
    }
    *out = d;
    return true;
}

bool virtio_mmio_find(uint32_t device_id, int *slot, struct virtio_dev *out)
{
    for (int i = *slot; i < PLAT_VIRTIO_SLOTS; i++) {
        struct virtio_dev d = {MMIO_VA(PLAT_VIRTIO_BASE) + (uintptr_t)i * PLAT_VIRTIO_STRIDE, 0, i};
        if (rd(&d, REG_MAGIC_VALUE) != VIRTIO_MMIO_MAGIC || rd(&d, REG_DEVICE_ID) != device_id) {
            continue;
        }
        d.version = rd(&d, REG_VERSION);
        if (d.version != 1 && d.version != 2) {
            continue;
        }
        claimed[i] = true;
        *out = d;
        *slot = i + 1;
        return true;
    }
    *slot = PLAT_VIRTIO_SLOTS;
    return false;
}

bool virtio_mmio_begin(struct virtio_dev *d, uint32_t features)
{
    wr(d, REG_STATUS, 0);
    arch_io_mb();
    wr(d, REG_STATUS, STATUS_ACK | STATUS_DRIVER);
    wr(d, REG_DEVICE_FEATURES_SEL, 0);
    uint32_t offered = rd(d, REG_DEVICE_FEATURES);
    wr(d, REG_DRIVER_FEATURES_SEL, 0);
    wr(d, REG_DRIVER_FEATURES, offered & features);
    if (d->version == 1) {
        wr(d, REG_GUEST_PAGE_SIZE, PAGE_SIZE);
        return true;
    }
    wr(d, REG_DRIVER_FEATURES_SEL, 1);
    wr(d, REG_DRIVER_FEATURES, 1); // VIRTIO_F_VERSION_1
    wr(d, REG_STATUS, STATUS_ACK | STATUS_DRIVER | STATUS_FEATURES_OK);
    return (rd(d, REG_STATUS) & STATUS_FEATURES_OK) != 0;
}

uint32_t virtio_mmio_device_features(struct virtio_dev *d)
{
    wr(d, REG_DEVICE_FEATURES_SEL, 0);
    return rd(d, REG_DEVICE_FEATURES);
}

bool virtio_mmio_queue(struct virtio_dev *d, uint32_t index, uint16_t size, struct virtq *q)
{
    wr(d, REG_QUEUE_SEL, index);
    uint32_t max = rd(d, REG_QUEUE_NUM_MAX);
    if (max == 0) {
        return false;
    }
    if (size > max) {
        size = (uint16_t)max;
    }
    wr(d, REG_QUEUE_NUM, size);
    // Descriptors and the available ring share the first page; the used ring starts the second,
    // which is the legacy layout with a page-sized alignment.
    paddr_t mem = alloc_pages(2);
    q->size = size;
    q->last_used = 0;
    q->desc = (struct vring_desc *)(uintptr_t)mem;
    q->avail = (volatile uint16_t *)(uintptr_t)(mem + size * sizeof(struct vring_desc));
    q->used = (volatile struct vring_used *)(uintptr_t)(mem + PAGE_SIZE);
    if (d->version == 2) {
        uint64_t desc = mem;
        uint64_t avail = (uint64_t)(uintptr_t)q->avail;
        uint64_t used = mem + PAGE_SIZE;
        wr(d, REG_QUEUE_DESC_LOW, (uint32_t)desc);
        wr(d, REG_QUEUE_DESC_HIGH, (uint32_t)(desc >> 32));
        wr(d, REG_QUEUE_DRIVER_LOW, (uint32_t)avail);
        wr(d, REG_QUEUE_DRIVER_HIGH, (uint32_t)(avail >> 32));
        wr(d, REG_QUEUE_DEVICE_LOW, (uint32_t)used);
        wr(d, REG_QUEUE_DEVICE_HIGH, (uint32_t)(used >> 32));
        wr(d, REG_QUEUE_READY, 1);
    } else {
        wr(d, REG_QUEUE_ALIGN, PAGE_SIZE);
        wr(d, REG_QUEUE_PFN, (uint32_t)(mem >> PAGE_SHIFT));
    }
    return true;
}

void virtio_mmio_ready(struct virtio_dev *d)
{
    uint32_t status = STATUS_ACK | STATUS_DRIVER | STATUS_DRIVER_OK;
    wr(d, REG_STATUS, d->version == 2 ? status | STATUS_FEATURES_OK : status);
    arch_io_mb();
}

void virtio_mmio_notify(struct virtio_dev *d, uint32_t queue)
{
    arch_io_mb();
    wr(d, REG_QUEUE_NOTIFY, queue);
}

uint32_t virtio_mmio_ack(struct virtio_dev *d)
{
    uint32_t isr = rd(d, REG_INTERRUPT_STATUS);
    if (isr) {
        wr(d, REG_INTERRUPT_ACK, isr);
    }
    return isr;
}

uint8_t virtio_cfg_read8(struct virtio_dev *d, uint32_t off)
{
    return *(volatile uint8_t *)(d->base + REG_CONFIG + off);
}

uint32_t virtio_cfg_read32(struct virtio_dev *d, uint32_t off)
{
    return rd(d, REG_CONFIG + off);
}

void virtio_cfg_write8(struct virtio_dev *d, uint32_t off, uint8_t v)
{
    *(volatile uint8_t *)(d->base + REG_CONFIG + off) = v;
}

void virtio_cfg_write32(struct virtio_dev *d, uint32_t off, uint32_t v)
{
    wr(d, REG_CONFIG + off, v);
}

void virtq_push(struct virtq *q, uint16_t head)
{
    uint16_t idx = q->avail[1];
    q->avail[2 + idx % q->size] = head;
    arch_io_mb();
    q->avail[1] = (uint16_t)(idx + 1);
    arch_io_mb();
}

bool virtq_pop(struct virtq *q, uint32_t *id, uint32_t *len)
{
    arch_io_mb();
    if (q->used->idx == q->last_used) {
        return false;
    }
    const volatile struct vring_used_elem *e = &q->used->ring[q->last_used % q->size];
    *id = e->id;
    if (len) {
        *len = e->len;
    }
    q->last_used++;
    return true;
}

static struct {
    void (*handler)(void *arg);
    void *arg;
} irq_handlers[PLAT_VIRTIO_SLOTS];

void virtio_mmio_set_irq(struct virtio_dev *d, void (*handler)(void *arg), void *arg)
{
    irq_handlers[d->slot].arg = arg;
    __atomic_store_n(&irq_handlers[d->slot].handler, handler, __ATOMIC_RELEASE);
    arch_irq_enable_line(IRQ_VIRTIO0 + (uint32_t)d->slot);
}

void virtio_mmio_clear_irq(struct virtio_dev *d)
{
    arch_irq_disable_line(IRQ_VIRTIO0 + (uint32_t)d->slot);
    __atomic_store_n(&irq_handlers[d->slot].handler, NULL, __ATOMIC_RELEASE);
}

bool virtio_mmio_dispatch(uint32_t irq)
{
    if (irq < IRQ_VIRTIO0 || irq >= IRQ_VIRTIO0 + PLAT_VIRTIO_SLOTS) {
        return false;
    }
    uint32_t slot = irq - IRQ_VIRTIO0;
    void (*handler)(void *) = __atomic_load_n(&irq_handlers[slot].handler, __ATOMIC_ACQUIRE);
    if (!handler) {
        return false;
    }
    handler(irq_handlers[slot].arg);
    return true;
}
