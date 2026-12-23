// FILE: kernel/drivers/virtio_blk.c
// VirtIO-blk MMIO driver supporting both Modern (v2) and Legacy (v1) transports

#include "virtio.h"
#include "kernel.h"
#include "mm.h"
#include "smp.h"

// QEMU virt VirtIO MMIO bus slots: 8 slots of 4 KiB starting at 0x10001000.
#define VIRTIO_MMIO_SLOT_BASE  0x10001000UL
#define VIRTIO_MMIO_SLOT_STRIDE 0x1000UL
#define VIRTIO_MMIO_SLOT_COUNT 8

#define VIRTIO_MMIO_MAGIC          0x74726976U // "virt"
#define VIRTIO_DEV_BLK             2U

// VirtIO MMIO register offsets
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

// Status bits
#define STATUS_ACK        1U
#define STATUS_DRIVER     2U
#define STATUS_DRIVER_OK  4U
#define STATUS_FEATURES_OK 8U

// Virtqueue descriptor flags
#define VIRTQ_DESC_F_NEXT  1U
#define VIRTQ_DESC_F_WRITE 2U

// VirtIO-blk request types
#define VIRTIO_BLK_T_IN  0U
#define VIRTIO_BLK_T_OUT 1U

#define VIRTQ_SIZE 8U

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VIRTQ_SIZE];
    uint16_t used_event;
} __attribute__((packed));

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[VIRTQ_SIZE];
    uint16_t avail_event;
} __attribute__((packed));

struct virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

static uintptr_t blk_base = 0;
static uint64_t blk_sectors = 0;
static bool blk_ready = false;
static struct spinlock blk_lock = SPINLOCK_INIT("virtio_blk");

static struct virtq_desc *vq_desc = NULL;
static struct virtq_avail *vq_avail = NULL;
static volatile struct virtq_used *vq_used = NULL;
static uint16_t vq_last_used_idx = 0;

// DMA-safe static request header, status byte, and bounce sector buffer
static struct virtio_blk_req_hdr req_hdr __attribute__((aligned(16)));
static volatile uint8_t req_status __attribute__((aligned(16)));
static uint8_t req_bounce[VIRTIO_BLK_SECTOR_SIZE] __attribute__((aligned(16)));

static inline uint32_t mmio_read32(uintptr_t base, uint32_t off)
{
    return *(volatile uint32_t *)(base + off);
}

static inline void mmio_write32(uintptr_t base, uint32_t off, uint32_t val)
{
    *(volatile uint32_t *)(base + off) = val;
}

static inline void mb(void)
{
    __asm__ __volatile__("fence iorw, iorw" ::: "memory");
}

bool virtio_blk_init(void)
{
    for (int i = 0; i < VIRTIO_MMIO_SLOT_COUNT; i++) {
        uintptr_t base = VIRTIO_MMIO_SLOT_BASE + (uintptr_t)i * VIRTIO_MMIO_SLOT_STRIDE;
        if (mmio_read32(base, REG_MAGIC_VALUE) != VIRTIO_MMIO_MAGIC) {
            continue;
        }
        uint32_t version = mmio_read32(base, REG_VERSION);
        uint32_t dev_id = mmio_read32(base, REG_DEVICE_ID);
        if (dev_id != VIRTIO_DEV_BLK || (version != 1 && version != 2)) {
            continue;
        }

        // 1. Reset device
        mmio_write32(base, REG_STATUS, 0);
        mb();

        // 2. Acknowledge and Driver status
        uint32_t status = STATUS_ACK | STATUS_DRIVER;
        mmio_write32(base, REG_STATUS, status);

        // 3. Negotiate minimal features (accept none for maximum simplicity)
        (void)mmio_read32(base, REG_DEVICE_FEATURES);
        mmio_write32(base, REG_DRIVER_FEATURES, 0);

        if (version == 2) {
            status |= STATUS_FEATURES_OK;
            mmio_write32(base, REG_STATUS, status);
            if (!(mmio_read32(base, REG_STATUS) & STATUS_FEATURES_OK)) {
                continue;
            }
        } else {
            mmio_write32(base, REG_GUEST_PAGE_SIZE, PAGE_SIZE);
        }

        // 4. Configure virtqueue 0 (allocate 2 contiguous zeroed pages for legacy/modern)
        mmio_write32(base, REG_QUEUE_SEL, 0);
        uint32_t max_q = mmio_read32(base, REG_QUEUE_NUM_MAX);
        if (max_q < VIRTQ_SIZE) {
            continue;
        }
        mmio_write32(base, REG_QUEUE_NUM, VIRTQ_SIZE);

        paddr_t vq_mem = alloc_pages(2);
        vq_desc = (struct virtq_desc *)(uintptr_t)vq_mem;
        vq_avail = (struct virtq_avail *)(uintptr_t)(vq_mem + VIRTQ_SIZE * sizeof(struct virtq_desc));
        vq_used = (volatile struct virtq_used *)(uintptr_t)(vq_mem + PAGE_SIZE);
        vq_last_used_idx = 0;

        if (version == 2) {
            uint64_t desc_pa = (uint64_t)(uintptr_t)vq_desc;
            uint64_t avail_pa = (uint64_t)(uintptr_t)vq_avail;
            uint64_t used_pa = (uint64_t)(uintptr_t)vq_used;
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

        // 5. Mark device ready
        status |= STATUS_DRIVER_OK;
        mmio_write32(base, REG_STATUS, status);
        mb();

        uint32_t cap_lo = mmio_read32(base, REG_CONFIG);
        uint32_t cap_hi = mmio_read32(base, REG_CONFIG + 4);
        blk_sectors = ((uint64_t)cap_hi << 32) | cap_lo;
        blk_base = base;
        blk_ready = true;
        return true;
    }

    return false;
}

uint64_t virtio_blk_capacity_sectors(void)
{
    return blk_sectors;
}

static int virtio_blk_rw(uint64_t sector, void *buf, bool is_write)
{
    if (!blk_ready || sector >= blk_sectors) {
        return -1;
    }

    spin_lock(&blk_lock);

    req_hdr.type = is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    req_hdr.reserved = 0;
    req_hdr.sector = sector;
    req_status = 0xff;

    if (is_write) {
        memcpy(req_bounce, buf, VIRTIO_BLK_SECTOR_SIZE);
    }

    // Descriptor 0: request header (device reads)
    vq_desc[0].addr = (uint64_t)(uintptr_t)&req_hdr;
    vq_desc[0].len = sizeof(req_hdr);
    vq_desc[0].flags = VIRTQ_DESC_F_NEXT;
    vq_desc[0].next = 1;

    // Descriptor 1: data buffer
    vq_desc[1].addr = (uint64_t)(uintptr_t)req_bounce;
    vq_desc[1].len = VIRTIO_BLK_SECTOR_SIZE;
    vq_desc[1].flags = VIRTQ_DESC_F_NEXT | (is_write ? 0 : VIRTQ_DESC_F_WRITE);
    vq_desc[1].next = 2;

    // Descriptor 2: status byte (device writes)
    vq_desc[2].addr = (uint64_t)(uintptr_t)&req_status;
    vq_desc[2].len = 1;
    vq_desc[2].flags = VIRTQ_DESC_F_WRITE;
    vq_desc[2].next = 0;

    vq_avail->ring[vq_avail->idx % VIRTQ_SIZE] = 0;
    mb();
    vq_avail->idx++;
    mb();

    mmio_write32(blk_base, REG_QUEUE_NOTIFY, 0);

    // Poll until device completes the request
    while (vq_used->idx == vq_last_used_idx) {
        mb();
    }
    vq_last_used_idx++;

    uint32_t isr = mmio_read32(blk_base, REG_INTERRUPT_STATUS);
    if (isr) {
        mmio_write32(blk_base, REG_INTERRUPT_ACK, isr);
    }

    if (req_status != 0) {
        spin_unlock(&blk_lock);
        return -1;
    }

    if (!is_write) {
        memcpy(buf, req_bounce, VIRTIO_BLK_SECTOR_SIZE);
    }
    spin_unlock(&blk_lock);
    return 0;
}

int virtio_blk_read_sector(uint64_t sector, void *buf)
{
    return virtio_blk_rw(sector, buf, false);
}

int virtio_blk_write_sector(uint64_t sector, const void *buf)
{
    return virtio_blk_rw(sector, (void *)(uintptr_t)buf, true);
}

int virtio_blk_read_block(uint64_t block_no, void *buf)
{
    uint8_t *dst = (uint8_t *)buf;
    uint64_t base_sec = block_no * (PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE);
    for (uint64_t i = 0; i < PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE; i++) {
        if (virtio_blk_read_sector(base_sec + i, dst + i * VIRTIO_BLK_SECTOR_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}

int virtio_blk_write_block(uint64_t block_no, const void *buf)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint64_t base_sec = block_no * (PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE);
    for (uint64_t i = 0; i < PAGE_SIZE / VIRTIO_BLK_SECTOR_SIZE; i++) {
        if (virtio_blk_write_sector(base_sec + i, src + i * VIRTIO_BLK_SECTOR_SIZE) != 0) {
            return -1;
        }
    }
    return 0;
}
