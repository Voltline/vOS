// FILE: kernel/drivers/udrv.c
// User-space drivers (docs/drivers.md): every VirtIO-MMIO device that no kernel driver took is a
// node /dev/drv/virtio-<kind><n>. Opening it (root, one process at a time) gives a driver its
// registers, its interrupts as port messages, and DMA memory; closing it resets the device.

#include "udrv.h"
#include "kernel.h"
#include "mm.h"
#include "port.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "virtio_mmio.h"
#include "vfs.h"

#define REG_INTERRUPT_STATUS 0x060
#define REG_INTERRUPT_ACK    0x064
#define REG_STATUS           0x070

#define DMA_MAX_PAGES 4096 // 16 MiB a device

// The registers of a VirtIO-MMIO device: 0x100 bytes of them, then its configuration space.
// A slot can be further apart than that (0x1000 on RISC-V), and the device decodes nothing in
// between: a read there faults in the kernel, so neither the reported size nor an access goes
// past this window.
#define REG_WINDOW 0x200UL

struct dma_hold {
    struct dma_hold *next;
    paddr_t pa;
    size_t pages;
};

struct udev {
    struct virtio_dev vdev;
    uint32_t device_id, vendor_id;
    struct spinlock lock;   // Taken by the interrupt handler
    bool open;
    struct port_post *post; // Where the interrupts go
    struct dma_hold *dma;   // Memory the device may still use: freed after the reset
    size_t dma_pages;
    char name[24];
};

static struct udev devs[PLAT_VIRTIO_SLOTS];
static int ndevs = -1;
static struct spinlock devs_lock = SPINLOCK_INIT("udrv");

static const char *kind_name(uint32_t id)
{
    switch (id) {
    case 1: return "net";
    case 2: return "blk";
    case 3: return "console";
    case 4: return "rng";
    case 5: return "balloon";
    case 9: return "9p";
    case 16: return "gpu";
    case 18: return "input";
    case 19: return "vsock";
    case 25: return "snd";
    default: return NULL;
    }
}

// Appends s, or n in decimal, to the name being built in out (size 24)
static size_t put(char *out, size_t at, const char *s)
{
    while (*s && at + 1 < 24) {
        out[at++] = *s++;
    }
    out[at] = 0;
    return at;
}

static size_t put_num(char *out, size_t at, uint32_t n)
{
    char digits[12];
    int k = 0;
    do {
        digits[k++] = (char)('0' + n % 10);
        n /= 10;
    } while (n && k < 11);
    char s[12];
    for (int i = 0; i < k; i++) {
        s[i] = digits[k - 1 - i];
    }
    s[k] = 0;
    return put(out, at, s);
}

static void scan(void)
{
    int counts[64] = {0};
    ndevs = 0;
    for (int slot = 0; slot < PLAT_VIRTIO_SLOTS; slot++) {
        struct virtio_dev vd;
        uint32_t id;
        if (virtio_mmio_claimed(slot) || !virtio_mmio_probe(slot, &vd, &id)) {
            continue;
        }
        struct udev *d = &devs[ndevs++];
        d->vdev = vd;
        d->device_id = id;
        d->vendor_id = *(volatile uint32_t *)(vd.base + 0x00c);
        spin_init(&d->lock, "udev");
        const char *kind = kind_name(id);
        int n = id < 64 ? counts[id]++ : 0;
        size_t at = put(d->name, 0, "virtio-");
        if (kind) {
            at = put(d->name, at, kind);
        } else {
            at = put_num(d->name, at, id);
            at = put(d->name, at, "-");
        }
        put_num(d->name, at, (uint32_t)n);
    }
}

static struct udev *dev_of(const struct vnode *vn)
{
    uint64_t i = vn->rdev & 0xff;
    return i < (uint64_t)ndevs ? &devs[i] : NULL;
}

// ===== DMA memory: a descriptor whose pages a shared mapping shows =====

struct dmabuf {
    struct vnode vn; // First, so that a vnode pointer is a buffer pointer
    paddr_t pa;
    size_t pages;
};

static int dma_get_page(struct vnode *vn, size_t index, paddr_t *out)
{
    struct dmabuf *b = (struct dmabuf *)(void *)vn;
    if (index >= b->pages) {
        return -ENXIO;
    }
    *out = b->pa + index * PAGE_SIZE;
    page_get(*out);
    return 0;
}

static ssize_t dma_rw(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn, (void)offset, (void)buf, (void)len, (void)flags;
    return -EINVAL;
}

static void dma_release(struct vnode *vn)
{
    struct dmabuf *b = (struct dmabuf *)(void *)vn;
    free_pages(b->pa, b->pages); // Mappings and the device keep their own references
    kfree(b);
}

static const struct vnode_ops dma_ops = {
    .read = dma_rw,
    .write = (ssize_t (*)(struct vnode *, size_t, const void *, size_t, int))dma_rw,
    .get_page = dma_get_page,
    .release = dma_release,
};

static void dma_unreserve(struct udev *d, size_t pages)
{
    spin_lock(&d->lock);
    d->dma_pages -= pages;
    spin_unlock(&d->lock);
}

static int dma_alloc(struct udev *d, struct udrv_dma *req)
{
    size_t pages = (req->size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages == 0 || pages > DMA_MAX_PAGES) {
        return -EINVAL;
    }
    // The share is taken before the memory is, so that two threads of a driver cannot both pass
    // the check; it goes back if anything after this fails.
    spin_lock(&d->lock);
    bool room = d->dma_pages + pages <= DMA_MAX_PAGES;
    if (room) {
        d->dma_pages += pages;
    }
    spin_unlock(&d->lock);
    if (!room) {
        return -ENOMEM;
    }
    paddr_t pa = alloc_pages_try(pages);
    if (!pa) {
        dma_unreserve(d, pages);
        return -ENOMEM;
    }
    memset((void *)(uintptr_t)pa, 0, pages * PAGE_SIZE);
    struct dma_hold *h = (struct dma_hold *)kzalloc(sizeof(*h));
    h->pa = pa;
    h->pages = pages;
    for (size_t i = 0; i < pages; i++) {
        page_get(pa + i * PAGE_SIZE); // The device's reference
    }
    struct dmabuf *b = (struct dmabuf *)kzalloc(sizeof(*b));
    vnode_init(&b->vn, S_IFCHR | 0600);
    b->vn.type = VNODE_CHARDEV;
    b->vn.dev = DEV_EVENT;
    b->vn.nlink = 1;
    b->vn.ops = &dma_ops;
    b->pa = pa;
    b->pages = pages;
    struct file *f = vfs_file_from_vnode(&b->vn, O_RDWR);
    int fd = proc_fd_alloc_flags(proc_current(), f, FD_CLOEXEC);
    if (fd < 0) {
        vfs_close(f);
        free_pages(pa, pages);
        kfree(h);
        dma_unreserve(d, pages);
        return fd;
    }
    spin_lock(&d->lock);
    h->next = d->dma;
    d->dma = h;
    spin_unlock(&d->lock);
    req->phys = pa;
    req->fd = fd;
    return 0;
}

// ===== The device node =====

static void dev_irq(void *arg)
{
    struct udev *d = (struct udev *)arg;
    volatile uint32_t *regs = (volatile uint32_t *)d->vdev.base;
    uint32_t status = regs[REG_INTERRUPT_STATUS / 4];
    if (status) {
        regs[REG_INTERRUPT_ACK / 4] = status;
    }
    spin_lock(&d->lock);
    if (d->post) {
        port_post_fire(d->post, status);
    }
    spin_unlock(&d->lock);
}

static int dev_open(struct vnode **vn, int flags)
{
    (void)flags;
    struct udev *d = dev_of(*vn);
    if (!d) {
        return -ENXIO;
    }
    spin_lock(&devs_lock);
    bool busy = d->open;
    d->open = true;
    spin_unlock(&devs_lock);
    return busy ? -EBUSY : 0;
}

// The driver is gone: stop the device before its memory goes back
static void dev_close(struct vnode *vn)
{
    struct udev *d = dev_of(vn);
    if (!d) {
        return;
    }
    virtio_mmio_clear_irq(&d->vdev);
    volatile uint32_t *regs = (volatile uint32_t *)d->vdev.base;
    regs[REG_STATUS / 4] = 0; // Reset: the device lets go of every queue
    arch_io_mb();
    spin_lock(&d->lock);
    struct port_post *post = d->post;
    d->post = NULL;
    struct dma_hold *dma = d->dma;
    d->dma = NULL;
    d->dma_pages = 0;
    spin_unlock(&d->lock);
    port_post_free(post);
    while (dma) {
        struct dma_hold *next = dma->next;
        free_pages(dma->pa, dma->pages);
        kfree(dma);
        dma = next;
    }
    spin_lock(&devs_lock);
    d->open = false;
    spin_unlock(&devs_lock);
}

static int set_irq(struct udev *d, const struct udrv_irq *req)
{
    struct port_post *post = NULL;
    if (req->port_fd >= 0) {
        int err = 0;
        post = port_post_new(req->port_fd, req->id, &err);
        if (!post) {
            return err;
        }
    }
    spin_lock(&d->lock);
    struct port_post *old = d->post;
    d->post = post;
    spin_unlock(&d->lock);
    port_post_free(old);
    if (post) {
        virtio_mmio_set_irq(&d->vdev, dev_irq, d);
    } else {
        virtio_mmio_clear_irq(&d->vdev);
    }
    return 0;
}

static uint32_t reg_window(void)
{
    return (uint32_t)(PLAT_VIRTIO_STRIDE < REG_WINDOW ? PLAT_VIRTIO_STRIDE : REG_WINDOW);
}

static int reg_access(struct udev *d, struct udrv_reg *r, bool write)
{
    // offset + width is compared the other way round: the sum itself would wrap in 32 bits, and
    // offset 0xfffffffc with width 4 would pass.
    uint32_t window = reg_window();
    if ((r->width != 1 && r->width != 2 && r->width != 4) || r->offset % r->width != 0 ||
        r->offset >= window || r->width > window - r->offset) {
        return -EINVAL;
    }
    uintptr_t at = d->vdev.base + r->offset;
    if (write) {
        arch_io_mb(); // What the driver wrote to DMA memory is there before the device looks
        switch (r->width) {
        case 1: *(volatile uint8_t *)at = (uint8_t)r->value; break;
        case 2: *(volatile uint16_t *)at = (uint16_t)r->value; break;
        default: *(volatile uint32_t *)at = (uint32_t)r->value; break;
        }
        arch_io_mb();
        return 0;
    }
    switch (r->width) {
    case 1: r->value = *(volatile uint8_t *)at; break;
    case 2: r->value = *(volatile uint16_t *)at; break;
    default: r->value = *(volatile uint32_t *)at; break;
    }
    arch_io_mb();
    return 0;
}

static int dev_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    struct udev *d = dev_of(vn);
    struct process *p = proc_current();
    if (!d) {
        return -ENXIO;
    }
    switch (req) {
    case UDRV_INFO: {
        struct udrv_info info = {
            .bus = UDRV_BUS_VIRTIO_MMIO,
            .device_id = d->device_id,
            .vendor_id = d->vendor_id,
            .version = d->vdev.version,
            .slot = (uint32_t)d->vdev.slot,
            .irq = IRQ_VIRTIO0 + (uint32_t)d->vdev.slot,
            .reg_size = reg_window(),
            .page_size = PAGE_SIZE,
        };
        return copy_to_user(p->root_pt, arg, &info, sizeof(info)) ? 0 : -EFAULT;
    }
    case UDRV_READ:
    case UDRV_WRITE: {
        struct udrv_reg r;
        if (!copy_from_user(p->root_pt, &r, arg, sizeof(r))) {
            return -EFAULT;
        }
        int err = reg_access(d, &r, req == UDRV_WRITE);
        if (err == 0 && req == UDRV_READ && !copy_to_user(p->root_pt, arg, &r, sizeof(r))) {
            return -EFAULT;
        }
        return err;
    }
    case UDRV_IRQ: {
        struct udrv_irq r;
        if (!copy_from_user(p->root_pt, &r, arg, sizeof(r))) {
            return -EFAULT;
        }
        return set_irq(d, &r);
    }
    case UDRV_DMA: {
        struct udrv_dma r;
        if (!copy_from_user(p->root_pt, &r, arg, sizeof(r))) {
            return -EFAULT;
        }
        int err = dma_alloc(d, &r);
        if (err == 0 && !copy_to_user(p->root_pt, arg, &r, sizeof(r))) {
            proc_fd_close(p, r.fd);
            return -EFAULT;
        }
        return err;
    }
    default:
        return -ENOTTY;
    }
}

static ssize_t dev_rw(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn, (void)offset, (void)buf, (void)len, (void)flags;
    return -EINVAL;
}

static const struct vnode_ops dev_ops = {
    .open = dev_open,
    .close = dev_close,
    .ioctl = dev_ioctl,
    .read = dev_rw,
    .write = (ssize_t (*)(struct vnode *, size_t, const void *, size_t, int))dev_rw,
};

int udrv_count(void)
{
    spin_lock(&devs_lock);
    if (ndevs < 0) {
        scan();
    }
    spin_unlock(&devs_lock);
    return ndevs;
}

const char *udrv_name(int i)
{
    return i >= 0 && i < ndevs ? devs[i].name : NULL;
}

const struct vnode_ops *udrv_ops(void)
{
    return &dev_ops;
}
