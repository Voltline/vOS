// FILE: user/apps/vrngd.c
// vrngd: the VirtIO entropy device's driver, in user space (docs/drivers.md). It drives
// /dev/drv/virtio-rng0 through its registers, takes its interrupts as port messages, keeps the
// kernel's pool mixed with what the device gives, and answers requests on /run/vrng.port:
// a message of id 1 holding a uint32_t count gets that many bytes (up to 4096) in reply.

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "vos_drv.h"
#include "vos_port.h"

#define REG_MAGIC          0x000
#define REG_VERSION        0x004
#define REG_DEVICE_ID      0x008
#define REG_DEV_FEATURES   0x010
#define REG_DEV_FEAT_SEL   0x014
#define REG_DRV_FEATURES   0x020
#define REG_DRV_FEAT_SEL   0x024
#define REG_GUEST_PAGE     0x028
#define REG_QUEUE_SEL      0x030
#define REG_QUEUE_NUM_MAX  0x034
#define REG_QUEUE_NUM      0x038
#define REG_QUEUE_ALIGN    0x03c
#define REG_QUEUE_PFN      0x040
#define REG_QUEUE_READY    0x044
#define REG_QUEUE_NOTIFY   0x050
#define REG_STATUS         0x070
#define REG_DESC_LOW       0x080
#define REG_DESC_HIGH      0x084
#define REG_DRIVER_LOW     0x090
#define REG_DRIVER_HIGH    0x094
#define REG_DEVICE_LOW     0x0a0
#define REG_DEVICE_HIGH    0x0a4

#define S_ACK         1U
#define S_DRIVER      2U
#define S_DRIVER_OK   4U
#define S_FEATURES_OK 8U

#define VIRTIO_RNG 4
#define QSIZE 8
#define BUF_SIZE 256
#define POOL_MAX 8192
#define REQ_MAX 4096
#define IRQ_MSG 1
#define REQ_GET 1

struct desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct used_elem {
    uint32_t id;
    uint32_t len;
};

static int dev = -1;
static struct udrv_info info;
static uint8_t *mem;        // Page 0: descriptors and the available ring; 1: used ring; 2: buffers
static uint64_t mem_phys;
static struct desc *descs;
static volatile uint16_t *avail;
static volatile uint16_t *used;     // flags, idx, then used_elem entries
static uint16_t last_used;
static uint8_t pool[POOL_MAX];
static size_t pool_len;
static unsigned long interrupts;

static void die(const char *what)
{
    fprintf(stderr, "vrngd: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void wr(uint32_t off, uint32_t v)
{
    if (udrv_write32(dev, off, v) != 0) {
        die("register write");
    }
}

static uint32_t rd(uint32_t off) { return udrv_read32(dev, off); }

static void setup(const char *node)
{
    dev = open(node, O_RDWR | O_CLOEXEC);
    if (dev < 0) {
        die(node);
    }
    if (ioctl(dev, UDRV_INFO, &info) != 0) {
        die("device info");
    }
    if (info.device_id != VIRTIO_RNG || rd(REG_MAGIC) != 0x74726976U) {
        fprintf(stderr, "vrngd: %s is not an entropy device\n", node);
        exit(1);
    }
    uint32_t page = info.page_size;
    wr(REG_STATUS, 0);
    wr(REG_STATUS, S_ACK | S_DRIVER);
    wr(REG_DEV_FEAT_SEL, 0);
    (void)rd(REG_DEV_FEATURES);
    wr(REG_DRV_FEAT_SEL, 0);
    wr(REG_DRV_FEATURES, 0); // Entropy devices have no features to agree on
    if (info.version == 2) {
        wr(REG_DRV_FEAT_SEL, 1);
        wr(REG_DRV_FEATURES, 1); // VIRTIO_F_VERSION_1
        wr(REG_STATUS, S_ACK | S_DRIVER | S_FEATURES_OK);
        if (!(rd(REG_STATUS) & S_FEATURES_OK)) {
            fprintf(stderr, "vrngd: the device refused the features\n");
            exit(1);
        }
    } else {
        wr(REG_GUEST_PAGE, page);
    }
    // Three pages of DMA memory, in the layout of a legacy queue with page alignment
    struct udrv_dma dma = {.size = 3 * page};
    if (ioctl(dev, UDRV_DMA, &dma) != 0) {
        die("DMA memory");
    }
    mem = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_SHARED, dma.fd, 0);
    if (mem == MAP_FAILED) {
        die("mapping DMA memory");
    }
    close(dma.fd); // The mapping keeps the memory
    mem_phys = dma.phys;
    wr(REG_QUEUE_SEL, 0);
    uint32_t max = rd(REG_QUEUE_NUM_MAX);
    if (max < QSIZE) {
        fprintf(stderr, "vrngd: queue 0 holds %u entries\n", max);
        exit(1);
    }
    wr(REG_QUEUE_NUM, QSIZE);
    descs = (struct desc *)mem;
    avail = (volatile uint16_t *)(mem + QSIZE * sizeof(struct desc));
    used = (volatile uint16_t *)(mem + page);
    uint64_t desc_pa = mem_phys;
    uint64_t avail_pa = mem_phys + QSIZE * sizeof(struct desc);
    uint64_t used_pa = mem_phys + page;
    if (info.version == 2) {
        wr(REG_DESC_LOW, (uint32_t)desc_pa);
        wr(REG_DESC_HIGH, (uint32_t)(desc_pa >> 32));
        wr(REG_DRIVER_LOW, (uint32_t)avail_pa);
        wr(REG_DRIVER_HIGH, (uint32_t)(avail_pa >> 32));
        wr(REG_DEVICE_LOW, (uint32_t)used_pa);
        wr(REG_DEVICE_HIGH, (uint32_t)(used_pa >> 32));
        wr(REG_QUEUE_READY, 1);
        wr(REG_STATUS, S_ACK | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
    } else {
        wr(REG_QUEUE_ALIGN, page);
        wr(REG_QUEUE_PFN, (uint32_t)(mem_phys / page));
        wr(REG_STATUS, S_ACK | S_DRIVER | S_DRIVER_OK);
    }
}

// Offer every buffer to the device
static void offer(void)
{
    uint16_t idx = avail[1];
    for (uint16_t i = 0; i < QSIZE; i++) {
        descs[i].addr = mem_phys + 2 * (uint64_t)info.page_size + (uint64_t)i * BUF_SIZE;
        descs[i].len = BUF_SIZE;
        descs[i].flags = 2; // The device writes it
        descs[i].next = 0;
        avail[2 + (idx + i) % QSIZE] = i;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    avail[1] = (uint16_t)(idx + QSIZE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    wr(REG_QUEUE_NOTIFY, 0); // The kernel orders the write after the ring's
}

// Take what the device filled into the pool; the number of buffers it returned
static int harvest(void)
{
    int n = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (used[1] != last_used) {
        const volatile struct used_elem *e =
            (const volatile struct used_elem *)(used + 2) + last_used % QSIZE;
        uint32_t id = e->id, len = e->len;
        last_used++;
        n++;
        if (id < QSIZE && len <= BUF_SIZE && pool_len + len <= POOL_MAX) {
            memcpy(pool + pool_len, mem + 2 * info.page_size + id * BUF_SIZE, len);
            pool_len += len;
        }
    }
    return n;
}

// Fill the pool to at least `want` bytes, waiting for the device's interrupts on `irq_rx`
static int fill(int irq_rx, size_t want)
{
    while (pool_len < want) {
        offer();
        int returned = 0;
        while (returned < QSIZE) {
            uint64_t w[4];
            int id = port_recv_short(irq_rx, 0, w);
            if (id < 0) {
                return -1;
            }
            if (id == IRQ_MSG) {
                interrupts += w[1];
            }
            returned += harvest();
        }
    }
    return 0;
}

static void take(uint8_t *out, size_t n)
{
    memcpy(out, pool, n);
    memmove(pool, pool + n, pool_len - n);
    pool_len -= n;
}

int main(int argc, char **argv)
{
    const char *node = argc > 1 ? argv[1] : "/dev/drv/virtio-rng0";
    const char *name = argc > 2 ? argv[2] : "/run/vrng.port";
    setup(node);
    int irq_rx = port_create(PORT_CLOEXEC);
    int irq_tx = port_send_right(irq_rx, PORT_CLOEXEC);
    if (irq_rx < 0 || irq_tx < 0) {
        die("port");
    }
    struct udrv_irq irq = {irq_tx, IRQ_MSG};
    if (ioctl(dev, UDRV_IRQ, &irq) != 0) {
        die("interrupts");
    }
    close(irq_tx); // The device holds its own
    // Mix the device's first bytes into the kernel's pool
    if (fill(irq_rx, 64) != 0) {
        die("first fill");
    }
    int rnd = open("/dev/random", O_WRONLY | O_CLOEXEC);
    if (rnd >= 0) {
        uint8_t seed[64];
        take(seed, sizeof(seed));
        (void)!write(rnd, seed, sizeof(seed));
        close(rnd);
    }
    int svc = port_create(PORT_CLOEXEC);
    unlink(name);
    if (svc < 0 || port_publish(svc, name, 0666) != 0) {
        die(name);
    }
    printf("vrngd: virtio-rng in slot %u (transport v%u), serving %s\n", info.slot, info.version, name);
    fflush(stdout);
    static uint8_t reply[REQ_MAX];
    for (;;) {
        uint32_t want = 0;
        struct port_msg m = port_msg_init(0, &want, 0);
        m.capacity = sizeof(want);
        if (port_recv(svc, &m, PORT_RECV_CLOEXEC, 0) != 0) {
            if (errno == EINTR || errno == EMSGSIZE) {
                continue;
            }
            die("receiving");
        }
        if (m.reply < 0) {
            continue;
        }
        uint32_t n = (m.id == REQ_GET && m.size == sizeof(want) && want <= REQ_MAX) ? want : 0;
        if (n > 0 && fill(irq_rx, n) == 0) {
            take(reply, n);
        } else {
            n = 0;
        }
        // The reply's id says how many interrupts the device has sent, for the tests
        struct port_msg a = port_msg_init((uint32_t)(interrupts & 0x7fffffff), reply, n);
        (void)port_send(m.reply, &a, 0, 0);
    }
}
