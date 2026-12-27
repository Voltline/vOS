// FILE: kernel/drivers/virtio_input.c
// VirtIO input devices (keyboard, mouse, tablet) as /dev/input/eventN in the Linux evdev format.
// Each device has one event queue that all readers share: the window server is its only reader.

#include "virtio_mmio.h"
#include "kernel.h"
#include "trace.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "trap.h"
#include "vfs.h"

#define INPUT_MAX     4
#define EVENTQ_SIZE   64
#define RING_EVENTS   512

#define CFG_SELECT  0
#define CFG_SUBSEL  1
#define CFG_SIZE    2
#define CFG_DATA    8

#define CFG_ID_NAME    0x01
#define CFG_ID_SERIAL  0x02
#define CFG_ID_DEVIDS  0x03
#define CFG_PROP_BITS  0x10
#define CFG_EV_BITS    0x11
#define CFG_ABS_INFO   0x12

#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_ABS 0x03
#define EV_MAX 0x1f
#define SYN_REPORT  0
#define SYN_DROPPED 3
#define ABS_CNT 64
#define KEY_BYTES 96 // KEY_MAX 0x2ff

struct virtio_input_event {
    uint16_t type;
    uint16_t code;
    uint32_t value;
};

struct input_event {
    int64_t sec;
    int64_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

struct input_absinfo {
    int32_t value, minimum, maximum, fuzz, flat, resolution;
};

struct input_dev {
    struct virtio_dev vdev;
    struct virtq eventq;
    struct virtio_input_event *bufs;
    struct spinlock lock;
    char name[129];
    uint16_t ids[4]; // bustype, vendor, product, version
    uint8_t props[16];
    uint8_t ev_bits[EV_MAX + 1][KEY_BYTES];
    struct input_absinfo abs[ABS_CNT];
    uint8_t key_state[KEY_BYTES];
    struct input_event ring[RING_EVENTS];
    size_t head, count; // Oldest event and how many are waiting
    bool dropping;      // Overflowed: discard up to the next SYN_REPORT
};

static struct input_dev *devs[INPUT_MAX];
static int ndevs;

static uint8_t cfg_query(struct input_dev *d, uint8_t select, uint8_t subsel, void *out, size_t max)
{
    virtio_cfg_write8(&d->vdev, CFG_SELECT, select);
    virtio_cfg_write8(&d->vdev, CFG_SUBSEL, subsel);
    uint8_t size = virtio_cfg_read8(&d->vdev, CFG_SIZE);
    size = size > max ? (uint8_t)max : size;
    for (uint8_t i = 0; i < size; i++) {
        ((uint8_t *)out)[i] = virtio_cfg_read8(&d->vdev, CFG_DATA + i);
    }
    return size;
}

static void set_bit(uint8_t *bits, unsigned n)
{
    bits[n / 8] |= (uint8_t)(1U << (n % 8));
}

static void clear_bit(uint8_t *bits, unsigned n)
{
    bits[n / 8] &= (uint8_t)~(1U << (n % 8));
}

static void post_buffer(struct input_dev *d, uint16_t i)
{
    d->eventq.desc[i] = (struct vring_desc){(uint64_t)(uintptr_t)&d->bufs[i],
                                            sizeof(struct virtio_input_event), VRING_DESC_F_WRITE, 0};
    virtq_push(&d->eventq, i);
}

static void queue_event(struct input_dev *d, const struct input_event *ev)
{
    if (d->count == RING_EVENTS) {
        // Like Linux: drop what is queued, report SYN_DROPPED, and skip to the next report.
        d->count = 0;
        d->dropping = true;
        uint64_t ns = realtime_ns();
        d->ring[d->head] = (struct input_event){(int64_t)(ns / 1000000000UL),
                                                (int64_t)(ns % 1000000000UL / 1000), EV_SYN, SYN_DROPPED, 0};
        d->count = 1;
    }
    if (d->dropping) {
        if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
            d->dropping = false;
        }
        return;
    }
    d->ring[(d->head + d->count) % RING_EVENTS] = *ev;
    d->count++;
}

static void input_irq(void *arg)
{
    struct input_dev *d = (struct input_dev *)arg;
    virtio_mmio_ack(&d->vdev);
    spin_lock(&d->lock);
    uint64_t ns = realtime_ns();
    bool got = false;
    uint32_t id;
    while (virtq_pop(&d->eventq, &id, NULL)) {
        struct virtio_input_event *v = &d->bufs[id % EVENTQ_SIZE];
        struct input_event ev = {(int64_t)(ns / 1000000000UL), (int64_t)(ns % 1000000000UL / 1000),
                                 v->type, v->code, (int32_t)v->value};
        if (ev.type == EV_KEY && ev.code < KEY_BYTES * 8) {
            (ev.value ? set_bit : clear_bit)(d->key_state, ev.code);
        } else if (ev.type == EV_ABS && ev.code < ABS_CNT) {
            d->abs[ev.code].value = ev.value;
        }
        queue_event(d, &ev);
        post_buffer(d, (uint16_t)(id % EVENTQ_SIZE));
        got = true;
    }
    spin_unlock(&d->lock);
    if (got) {
        TRACE(TRACE_INPUT_BATCH, 0, 0, 0);
        virtio_mmio_notify(&d->vdev, 0);
        proc_wakeup_io(d);
    }
}

static bool input_probe(struct virtio_dev *vdev)
{
    if (!virtio_mmio_begin(vdev, 0)) {
        return false;
    }
    struct input_dev *d = (struct input_dev *)kzalloc(sizeof(*d));
    d->vdev = *vdev;
    spin_init(&d->lock, "virtio_input");
    if (!virtio_mmio_queue(vdev, 0, EVENTQ_SIZE, &d->eventq)) {
        kfree(d);
        return false;
    }
    cfg_query(d, CFG_ID_NAME, 0, d->name, sizeof(d->name) - 1);
    uint8_t ids[8] = {0};
    cfg_query(d, CFG_ID_DEVIDS, 0, ids, sizeof(ids));
    for (int i = 0; i < 4; i++) {
        d->ids[i] = (uint16_t)(ids[2 * i] | ids[2 * i + 1] << 8);
    }
    cfg_query(d, CFG_PROP_BITS, 0, d->props, sizeof(d->props));
    set_bit(d->ev_bits[0], EV_SYN);
    set_bit(d->ev_bits[EV_SYN], SYN_REPORT);
    for (unsigned type = 1; type <= EV_MAX; type++) {
        if (cfg_query(d, CFG_EV_BITS, (uint8_t)type, d->ev_bits[type], KEY_BYTES) > 0) {
            set_bit(d->ev_bits[0], type);
        }
    }
    for (unsigned axis = 0; axis < ABS_CNT; axis++) {
        uint32_t info[5] = {0};
        if (d->ev_bits[EV_ABS][axis / 8] & (1U << (axis % 8))) {
            cfg_query(d, CFG_ABS_INFO, (uint8_t)axis, info, sizeof(info));
            d->abs[axis] = (struct input_absinfo){0, (int32_t)info[0], (int32_t)info[1], (int32_t)info[2],
                                                  (int32_t)info[3], (int32_t)info[4]};
        }
    }
    d->bufs = (struct virtio_input_event *)(uintptr_t)alloc_page();
    for (uint16_t i = 0; i < d->eventq.size; i++) {
        post_buffer(d, i);
    }
    virtio_mmio_ready(vdev);
    virtio_mmio_notify(vdev, 0);
    virtio_mmio_set_irq(vdev, input_irq, d);
    devs[ndevs++] = d;
    printf("[INIT] VirtIO-input: /dev/input/event%d is \"%s\"\n", ndevs - 1, d->name);
    return true;
}

void virtio_input_init(void)
{
    int slot = 0;
    struct virtio_dev vdev;
    while (ndevs < INPUT_MAX && virtio_mmio_find(VIRTIO_DEV_INPUT, &slot, &vdev)) {
        input_probe(&vdev);
    }
}

int virtio_input_count(void)
{
    return ndevs;
}

static struct input_dev *dev_of(struct vnode *vn)
{
    unsigned minor = (unsigned)(vn->rdev & 0xff);
    return minor >= 64 && minor < 64 + (unsigned)ndevs ? devs[minor - 64] : NULL;
}

static ssize_t input_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct input_dev *d = dev_of(vn);
    if (!d) {
        return -ENODEV;
    }
    if (len < sizeof(struct input_event)) {
        return -EINVAL;
    }
    spin_lock(&d->lock);
    while (d->count == 0) {
        if (flags & O_NONBLOCK) {
            spin_unlock(&d->lock);
            return -EAGAIN;
        }
        int err = proc_sleep(d, &d->lock, 0, true);
        if (err != 0) {
            spin_unlock(&d->lock);
            return -ERESTARTSYS;
        }
    }
    size_t n = 0;
    while (d->count > 0 && (n + 1) * sizeof(struct input_event) <= len) {
        ((struct input_event *)buf)[n++] = d->ring[d->head];
        d->head = (d->head + 1) % RING_EVENTS;
        d->count--;
    }
    spin_unlock(&d->lock);
    return (ssize_t)(n * sizeof(struct input_event));
}

static ssize_t input_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)buf;
    (void)flags;
    return len % sizeof(struct input_event) == 0 ? (ssize_t)len : -EINVAL; // LEDs are not passed on
}

static short input_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct input_dev *d = dev_of(vn);
    if (!d) {
        return (short)(POLLERR | POLLHUP);
    }
    poll_register(d);
    short revents = (short)(events & POLLOUT);
    if (__atomic_load_n(&d->count, __ATOMIC_RELAXED) > 0) {
        revents |= (short)(events & POLLIN);
    }
    return revents;
}

static int copy_bits(vaddr_t arg, const void *src, size_t have, size_t want)
{
    size_t n = have < want ? have : want;
    if (!copy_to_user(proc_current()->root_pt, arg, src, n)) {
        return -EFAULT;
    }
    return (int)n;
}

static int input_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    struct input_dev *d = dev_of(vn);
    if (!d) {
        return -ENODEV;
    }
    unsigned dir = (unsigned)(req >> 30) & 3;
    unsigned size = (unsigned)(req >> 16) & 0x3fff;
    unsigned type = (unsigned)(req >> 8) & 0xff;
    unsigned nr = (unsigned)req & 0xff;
    if (type != 'E') {
        return -ENOTTY;
    }
    paddr_t pt = proc_current()->root_pt;
    if (dir == 2) { // _IOR
        if (nr == 0x01) { // EVIOCGVERSION
            int32_t version = 0x010001;
            return copy_to_user(pt, arg, &version, sizeof(version)) ? 0 : -EFAULT;
        }
        if (nr == 0x02) { // EVIOCGID
            return copy_to_user(pt, arg, d->ids, sizeof(d->ids)) ? 0 : -EFAULT;
        }
        if (nr == 0x03) { // EVIOCGREP: no autorepeat from these devices
            uint32_t rep[2] = {250, 33};
            return copy_to_user(pt, arg, rep, sizeof(rep)) ? 0 : -EFAULT;
        }
        if (nr == 0x06) { // EVIOCGNAME(len)
            size_t n = 0;
            while (d->name[n]) {
                n++;
            }
            return copy_bits(arg, d->name, n + 1, size);
        }
        if (nr == 0x07) { // EVIOCGPHYS(len)
            char phys[24] = "virtio-mmio/input0";
            phys[17] = (char)('0' + (int)((vn->rdev & 0xff) - 64));
            return copy_bits(arg, phys, 19, size);
        }
        if (nr == 0x08) { // EVIOCGUNIQ(len)
            return -ENOENT;
        }
        if (nr == 0x09) { // EVIOCGPROP(len)
            return copy_bits(arg, d->props, sizeof(d->props), size);
        }
        if (nr == 0x18) { // EVIOCGKEY(len)
            spin_lock(&d->lock);
            uint8_t keys[KEY_BYTES];
            memcpy(keys, d->key_state, sizeof(keys));
            spin_unlock(&d->lock);
            return copy_bits(arg, keys, sizeof(keys), size);
        }
        if (nr == 0x19 || nr == 0x1a || nr == 0x1b) { // EVIOCGLED, EVIOCGSND, EVIOCGSW
            uint8_t zero[KEY_BYTES] = {0};
            return copy_bits(arg, zero, sizeof(zero), size);
        }
        if (nr >= 0x20 && nr <= 0x20 + EV_MAX) { // EVIOCGBIT(ev, len)
            return copy_bits(arg, d->ev_bits[nr - 0x20], KEY_BYTES, size);
        }
        if (nr >= 0x40 && nr < 0x40 + ABS_CNT) { // EVIOCGABS(abs)
            struct input_absinfo info = d->abs[nr - 0x40];
            return copy_to_user(pt, arg, &info, size < sizeof(info) ? size : sizeof(info)) ? 0 : -EFAULT;
        }
    } else if (dir == 1) { // _IOW
        if (nr == 0x90 || nr == 0x91 || nr == 0xa0) { // EVIOCGRAB, EVIOCREVOKE, EVIOCSCLOCKID
            return 0;
        }
        if (nr == 0x03) { // EVIOCSREP
            return 0;
        }
    }
    return -EINVAL;
}

static const struct vnode_ops input_ops = {
    .read = input_read,
    .write = input_write,
    .poll = input_poll,
    .ioctl = input_ioctl,
};

const struct vnode_ops *virtio_input_ops(void)
{
    return &input_ops;
}
