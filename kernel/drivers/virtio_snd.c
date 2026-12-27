// FILE: kernel/drivers/virtio_snd.c
// VirtIO-sound (VirtIO 1.2) MMIO driver exposing a simple PCM playback device at /dev/dsp.

#include "virtio_mmio.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "vfs.h"

// Shared ioctl ABI (mirrors user/include/vos_dsp.h)
#define VOSDSP_FMT_U8     1U
#define VOSDSP_FMT_S16LE  2U
#define VOSDSP_FMT_S32LE  3U
#define VOSDSP_FMT_F32LE  4U
#define VOSDSP_SET_PARAMS 0x5620UL
#define VOSDSP_GET_PARAMS 0x5621UL
#define VOSDSP_DRAIN      0x5622UL
#define VOSDSP_RESET      0x5623UL
#define VOSDSP_GET_VOLUME 0x5624UL
#define VOSDSP_SET_VOLUME 0x5625UL

struct vos_dsp_params {
    uint32_t rate;
    uint32_t channels;
    uint32_t format;
    uint32_t period_bytes;
};

struct vos_dsp_volume {
    uint32_t volume;
    uint32_t mute;
};

// VirtIO-sound control codes and statuses
#define VSND_R_PCM_INFO       0x0100U
#define VSND_R_PCM_SET_PARAMS 0x0101U
#define VSND_R_PCM_PREPARE    0x0102U
#define VSND_R_PCM_RELEASE    0x0103U
#define VSND_R_PCM_START      0x0104U
#define VSND_R_PCM_STOP       0x0105U

#define VSND_S_OK             0x8000U

// VirtIO-sound PCM formats (VirtIO 1.2 section 5.14.6.6.1)
#define VSND_PCM_FMT_U8    2U
#define VSND_PCM_FMT_S16   5U
#define VSND_PCM_FMT_S32   17U
#define VSND_PCM_FMT_FLOAT 19U

// VirtIO-sound PCM rates
#define VSND_PCM_RATE_8000  1U
#define VSND_PCM_RATE_11025 2U
#define VSND_PCM_RATE_16000 3U
#define VSND_PCM_RATE_22050 4U
#define VSND_PCM_RATE_32000 5U
#define VSND_PCM_RATE_44100 6U
#define VSND_PCM_RATE_48000 7U
#define VSND_PCM_RATE_88200 9U
#define VSND_PCM_RATE_96000 10U

#define VSND_DIR_OUTPUT 0U

#define VSND_Q_CTRL  0U
#define VSND_Q_EVENT 1U
#define VSND_Q_TX    2U
#define VSND_Q_RX    3U

#define TX_SLOTS      8
#define MAX_PERIOD    4096U
#define MAX_STREAMS   8

struct vsnd_hdr {
    uint32_t code;
};

struct vsnd_query_info {
    struct vsnd_hdr hdr;
    uint32_t start_id;
    uint32_t count;
    uint32_t size;
};

struct vsnd_pcm_info {
    uint32_t hda_fn_nid;
    uint32_t features;
    uint64_t formats;
    uint64_t rates;
    uint8_t direction;
    uint8_t channels_min;
    uint8_t channels_max;
    uint8_t padding[5];
};

struct vsnd_pcm_hdr {
    struct vsnd_hdr hdr;
    uint32_t stream_id;
};

struct vsnd_pcm_set_params {
    struct vsnd_pcm_hdr hdr;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint32_t features;
    uint8_t channels;
    uint8_t format;
    uint8_t rate;
    uint8_t padding;
};

struct vsnd_pcm_xfer {
    uint32_t stream_id;
};

struct vsnd_pcm_status {
    uint32_t status;
    uint32_t latency_bytes;
};

struct tx_slot {
    struct vsnd_pcm_xfer xfer;
    struct vsnd_pcm_status status;
    uint8_t *buf;
    bool in_flight;
};

static struct virtio_dev snd;
static struct virtq ctrlq, eventq, txq, rxq;
static bool snd_ready;
static uint32_t playback_stream;
static uint32_t num_streams;
static struct spinlock snd_lock = SPINLOCK_INIT("virtio_snd");

// Control DMA page
static uint8_t *ctrl_page;
static bool ctrl_done;
static bool ctrl_busy;

// Playback state (protected by snd_lock)
static bool dsp_opened;
static bool stream_started;
static struct vos_dsp_params cur_params;
static struct tx_slot tx_slots[TX_SLOTS];
static int tx_inflight;
static int next_slot;
static uint32_t partial_len;

// Master mixer state (protected by snd_lock; persists across dsp open/close)
static uint32_t master_volume = 100U;
static uint32_t master_mute = 0U;

static uint8_t map_rate(uint32_t hz)
{
    switch (hz) {
    case 8000:  return VSND_PCM_RATE_8000;
    case 11025: return VSND_PCM_RATE_11025;
    case 16000: return VSND_PCM_RATE_16000;
    case 22050: return VSND_PCM_RATE_22050;
    case 32000: return VSND_PCM_RATE_32000;
    case 44100: return VSND_PCM_RATE_44100;
    case 48000: return VSND_PCM_RATE_48000;
    case 88200: return VSND_PCM_RATE_88200;
    case 96000: return VSND_PCM_RATE_96000;
    default:    return 0;
    }
}

static uint8_t map_format(uint32_t fmt, uint32_t *sample_bytes)
{
    switch (fmt) {
    case VOSDSP_FMT_U8:    *sample_bytes = 1; return VSND_PCM_FMT_U8;
    case VOSDSP_FMT_S16LE: *sample_bytes = 2; return VSND_PCM_FMT_S16;
    case VOSDSP_FMT_S32LE: *sample_bytes = 4; return VSND_PCM_FMT_S32;
    case VOSDSP_FMT_F32LE: *sample_bytes = 4; return VSND_PCM_FMT_FLOAT;
    default:               *sample_bytes = 0; return 0;
    }
}

static void reset_defaults_locked(void)
{
    cur_params.rate = 44100;
    cur_params.channels = 2;
    cur_params.format = VOSDSP_FMT_S16LE;
    cur_params.period_bytes = MAX_PERIOD;
}

static void reap_ctrl_locked(void)
{
    uint32_t id;
    bool woke = false;
    while (virtq_pop(&ctrlq, &id, NULL)) {
        ctrl_done = true;
        woke = true;
    }
    if (woke) {
        proc_wakeup_io(&ctrl_done);
    }
}

static void reap_tx_locked(void)
{
    uint32_t id;
    bool woke = false;
    while (virtq_pop(&txq, &id, NULL)) {
        int slot = (int)(id / 3);
        if (slot >= 0 && slot < TX_SLOTS && tx_slots[slot].in_flight) {
            tx_slots[slot].in_flight = false;
            tx_inflight--;
            woke = true;
        }
    }
    if (woke) {
        proc_wakeup_io(&tx_inflight);
    }
}

static void snd_irq(void *arg)
{
    (void)arg;
    spin_lock(&snd_lock);
    virtio_mmio_ack(&snd);
    reap_ctrl_locked();
    reap_tx_locked();
    spin_unlock(&snd_lock);
}

static uint32_t ctrl_cmd_locked(const void *req, uint32_t req_len, void *extra, uint32_t extra_len)
{
    while (ctrl_busy) {
        if (snd_ready && smp_cpu()->noff == 1) {
            (void)proc_sleep(&ctrl_busy, &snd_lock, 0, false);
        } else {
            __asm__ __volatile__("" ::: "memory");
        }
    }
    ctrl_busy = true;
    uint8_t *req_buf = ctrl_page;
    uint8_t *resp_buf = ctrl_page + 256;
    uint8_t *extra_buf = ctrl_page + 512;
    memcpy(req_buf, req, req_len);
    memset(resp_buf, 0, sizeof(struct vsnd_hdr));
    if (extra && extra_len > 0) {
        memset(extra_buf, 0, extra_len);
    }
    ctrl_done = false;
    ctrlq.desc[0] = (struct vring_desc){(uint64_t)(uintptr_t)req_buf, req_len, VRING_DESC_F_NEXT, 1};
    if (extra && extra_len > 0) {
        ctrlq.desc[1] = (struct vring_desc){(uint64_t)(uintptr_t)resp_buf, sizeof(struct vsnd_hdr),
                                            VRING_DESC_F_WRITE | VRING_DESC_F_NEXT, 2};
        ctrlq.desc[2] = (struct vring_desc){(uint64_t)(uintptr_t)extra_buf, extra_len,
                                            VRING_DESC_F_WRITE, 0};
    } else {
        ctrlq.desc[1] = (struct vring_desc){(uint64_t)(uintptr_t)resp_buf, sizeof(struct vsnd_hdr),
                                            VRING_DESC_F_WRITE, 0};
    }
    virtq_push(&ctrlq, 0);
    virtio_mmio_notify(&snd, VSND_Q_CTRL);
    while (!ctrl_done) {
        reap_ctrl_locked();
        if (ctrl_done) {
            break;
        }
        if (snd_ready && smp_cpu()->noff == 1) {
            (void)proc_sleep(&ctrl_done, &snd_lock, 0, false);
        } else {
            __asm__ __volatile__("" ::: "memory");
        }
    }
    if (extra && extra_len > 0) {
        memcpy(extra, extra_buf, extra_len);
    }
    uint32_t code = ((struct vsnd_hdr *)resp_buf)->code;
    ctrl_busy = false;
    proc_wakeup_io(&ctrl_busy);
    return code;
}

static uint32_t pcm_simple_cmd_locked(uint32_t code)
{
    struct vsnd_pcm_hdr req;
    req.hdr.code = code;
    req.stream_id = playback_stream;
    return ctrl_cmd_locked(&req, sizeof(req), NULL, 0);
}

static int ensure_started_locked(void)
{
    if (stream_started) {
        return 0;
    }
    uint32_t sample_bytes = 0;
    uint8_t fmt = map_format(cur_params.format, &sample_bytes);
    uint8_t rate = map_rate(cur_params.rate);
    if (!fmt || !rate || cur_params.channels < 1 || cur_params.channels > 2) {
        return -EINVAL;
    }
    struct vsnd_pcm_set_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.hdr.hdr.code = VSND_R_PCM_SET_PARAMS;
    sp.hdr.stream_id = playback_stream;
    sp.period_bytes = cur_params.period_bytes;
    sp.buffer_bytes = cur_params.period_bytes * TX_SLOTS;
    sp.channels = (uint8_t)cur_params.channels;
    sp.format = fmt;
    sp.rate = rate;

    uint32_t rc = ctrl_cmd_locked(&sp, sizeof(sp), NULL, 0);
    if (rc != VSND_S_OK) {
        printf("[WARN] virtio_snd: SET_PARAMS failed (code=0x%x)\n", rc);
        return -EIO;
    }
    rc = pcm_simple_cmd_locked(VSND_R_PCM_PREPARE);
    if (rc != VSND_S_OK) {
        printf("[WARN] virtio_snd: PREPARE failed (code=0x%x)\n", rc);
        return -EIO;
    }
    rc = pcm_simple_cmd_locked(VSND_R_PCM_START);
    if (rc != VSND_S_OK) {
        printf("[WARN] virtio_snd: START failed (code=0x%x)\n", rc);
        (void)pcm_simple_cmd_locked(VSND_R_PCM_RELEASE);
        return -EIO;
    }
    stream_started = true;
    return 0;
}

// Apply software gain/mute in place using integer-only arithmetic (kernel has no FP).
static void apply_gain_locked(uint8_t *buf, uint32_t len)
{
    uint32_t vol = master_volume;
    if (!master_mute && vol >= 100U) {
        return;
    }
    if (master_mute || vol == 0U) {
        uint8_t pad = (cur_params.format == VOSDSP_FMT_U8) ? 0x80U : 0x00U;
        memset(buf, pad, len);
        return;
    }
    switch (cur_params.format) {
    case VOSDSP_FMT_U8:
        for (uint32_t i = 0; i < len; i++) {
            int32_t d = (int32_t)buf[i] - 128;
            d = (d * (int32_t)vol) / 100;
            buf[i] = (uint8_t)(d + 128);
        }
        break;
    case VOSDSP_FMT_S16LE:
        for (uint32_t i = 0; i + 2U <= len; i += 2U) {
            uint16_t u = (uint16_t)buf[i] | ((uint16_t)buf[i + 1] << 8);
            int32_t s = (int16_t)u;
            s = (s * (int32_t)vol) / 100;
            uint16_t out = (uint16_t)(int16_t)s;
            buf[i] = (uint8_t)(out & 0xffU);
            buf[i + 1] = (uint8_t)(out >> 8);
        }
        break;
    case VOSDSP_FMT_S32LE:
        for (uint32_t i = 0; i + 4U <= len; i += 4U) {
            uint32_t u = (uint32_t)buf[i] | ((uint32_t)buf[i + 1] << 8) |
                         ((uint32_t)buf[i + 2] << 16) | ((uint32_t)buf[i + 3] << 24);
            int64_t s = ((int64_t)(int32_t)u * (int64_t)vol) / 100;
            uint32_t out = (uint32_t)(int32_t)s;
            buf[i] = (uint8_t)(out & 0xffU);
            buf[i + 1] = (uint8_t)((out >> 8) & 0xffU);
            buf[i + 2] = (uint8_t)((out >> 16) & 0xffU);
            buf[i + 3] = (uint8_t)((out >> 24) & 0xffU);
        }
        break;
    case VOSDSP_FMT_F32LE:
        for (uint32_t i = 0; i + 4U <= len; i += 4U) {
            uint32_t bits = (uint32_t)buf[i] | ((uint32_t)buf[i + 1] << 8) |
                            ((uint32_t)buf[i + 2] << 16) | ((uint32_t)buf[i + 3] << 24);
            uint32_t sign = bits >> 31;
            uint32_t exp = (bits >> 23) & 0xffU;
            uint32_t mant = bits & 0x7fffffU;
            if (exp == 0xffU) {
                continue;
            }
            uint32_t out = sign << 31;
            if (exp != 0U) {
                uint64_t m = ((uint64_t)(0x800000U | mant) * (uint64_t)vol) / 100ULL;
                while (m != 0ULL && (m & 0x800000ULL) == 0ULL && exp > 1U) {
                    m <<= 1;
                    exp--;
                }
                if (m & 0x800000ULL) {
                    out = (sign << 31) | (exp << 23) | ((uint32_t)m & 0x7fffffU);
                }
            }
            buf[i] = (uint8_t)(out & 0xffU);
            buf[i + 1] = (uint8_t)((out >> 8) & 0xffU);
            buf[i + 2] = (uint8_t)((out >> 16) & 0xffU);
            buf[i + 3] = (uint8_t)((out >> 24) & 0xffU);
        }
        break;
    default:
        break;
    }
}

static void submit_slot_locked(int slot, uint32_t len)
{
    struct tx_slot *s = &tx_slots[slot];
    apply_gain_locked(s->buf, len);
    s->xfer.stream_id = playback_stream;
    s->status.status = 0;
    s->status.latency_bytes = 0;
    s->in_flight = true;
    uint16_t base = (uint16_t)(slot * 3);
    txq.desc[base] = (struct vring_desc){(uint64_t)(uintptr_t)&s->xfer, sizeof(s->xfer),
                                         VRING_DESC_F_NEXT, (uint16_t)(base + 1)};
    txq.desc[base + 1] = (struct vring_desc){(uint64_t)(uintptr_t)s->buf, len,
                                             VRING_DESC_F_NEXT, (uint16_t)(base + 2)};
    txq.desc[base + 2] = (struct vring_desc){(uint64_t)(uintptr_t)&s->status, sizeof(s->status),
                                             VRING_DESC_F_WRITE, 0};
    tx_inflight++;
    virtq_push(&txq, base);
    virtio_mmio_notify(&snd, VSND_Q_TX);
}

static int wait_slot_free_locked(int slot, bool intr)
{
    uint64_t deadline = monotonic_ns() + 3000ULL * 1000000ULL;
    while (tx_slots[slot].in_flight) {
        reap_tx_locked();
        if (!tx_slots[slot].in_flight) {
            break;
        }
        uint64_t now = monotonic_ns();
        if (now >= deadline) {
            return -ETIMEDOUT;
        }
        int err = proc_sleep(&tx_inflight, &snd_lock, deadline, intr);
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

static void flush_partial_locked(void)
{
    if (partial_len == 0) {
        return;
    }
    if (!stream_started && ensure_started_locked() != 0) {
        partial_len = 0;
        return;
    }
    uint32_t period = cur_params.period_bytes;
    if (partial_len < period) {
        // Silence fill: 0x80 for unsigned 8-bit PCM, 0x00 for signed/float.
        uint8_t pad = (cur_params.format == VOSDSP_FMT_U8) ? 0x80U : 0x00U;
        memset(tx_slots[next_slot].buf + partial_len, pad, period - partial_len);
    }
    submit_slot_locked(next_slot, period);
    next_slot = (next_slot + 1) % TX_SLOTS;
    partial_len = 0;
}

static int drain_locked(bool intr)
{
    flush_partial_locked();
    uint64_t deadline = monotonic_ns() + 3000ULL * 1000000ULL;
    while (tx_inflight > 0) {
        reap_tx_locked();
        if (tx_inflight == 0) {
            break;
        }
        if (monotonic_ns() >= deadline) {
            return -ETIMEDOUT;
        }
        int err = proc_sleep(&tx_inflight, &snd_lock, deadline, intr);
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

static void stop_release_locked(void)
{
    if (stream_started) {
        (void)pcm_simple_cmd_locked(VSND_R_PCM_STOP);
        (void)pcm_simple_cmd_locked(VSND_R_PCM_RELEASE);
        stream_started = false;
    }
    reap_tx_locked();
    for (int i = 0; i < TX_SLOTS; i++) {
        tx_slots[i].in_flight = false;
    }
    tx_inflight = 0;
    next_slot = 0;
    partial_len = 0;
}

static int dsp_open(struct vnode **vn, int flags)
{
    (void)vn;
    (void)flags;
    if (!snd_ready) {
        return -ENODEV;
    }
    spin_lock(&snd_lock);
    if (dsp_opened) {
        spin_unlock(&snd_lock);
        return -EBUSY;
    }
    dsp_opened = true;
    reset_defaults_locked();
    partial_len = 0;
    spin_unlock(&snd_lock);
    return 0;
}

static void dsp_close(struct vnode *vn)
{
    (void)vn;
    if (!snd_ready) {
        return;
    }
    spin_lock(&snd_lock);
    if (stream_started || partial_len > 0) {
        (void)drain_locked(false);
        stop_release_locked();
    }
    dsp_opened = false;
    spin_unlock(&snd_lock);
}

static ssize_t dsp_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)flags;
    if (!snd_ready) {
        return -ENODEV;
    }
    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;

    spin_lock(&snd_lock);
    int err = ensure_started_locked();
    if (err != 0) {
        spin_unlock(&snd_lock);
        return err;
    }
    uint32_t period = cur_params.period_bytes;
    while (done < len) {
        err = wait_slot_free_locked(next_slot, true);
        if (err != 0) {
            spin_unlock(&snd_lock);
            return done > 0 ? (ssize_t)done : err;
        }
        uint32_t space = period - partial_len;
        size_t chunk = len - done;
        if (chunk > space) {
            chunk = space;
        }
        memcpy(tx_slots[next_slot].buf + partial_len, src + done, chunk);
        partial_len += (uint32_t)chunk;
        done += chunk;
        if (partial_len == period) {
            submit_slot_locked(next_slot, period);
            next_slot = (next_slot + 1) % TX_SLOTS;
            partial_len = 0;
        }
    }
    spin_unlock(&snd_lock);
    return (ssize_t)done;
}

static int snd_volume_ioctl(unsigned long req, vaddr_t arg)
{
    struct process *p = proc_current();
    switch (req) {
    case VOSDSP_GET_VOLUME: {
        struct vos_dsp_volume out;
        spin_lock(&snd_lock);
        out.volume = master_volume;
        out.mute = master_mute;
        spin_unlock(&snd_lock);
        return copy_to_user(p->root_pt, arg, &out, sizeof(out)) ? 0 : -EFAULT;
    }
    case VOSDSP_SET_VOLUME: {
        struct vos_dsp_volume in;
        if (!copy_from_user(p->root_pt, &in, arg, sizeof(in))) {
            return -EFAULT;
        }
        if (in.volume > 100U) {
            return -EINVAL;
        }
        in.mute = in.mute ? 1U : 0U;
        spin_lock(&snd_lock);
        master_volume = in.volume;
        master_mute = in.mute;
        spin_unlock(&snd_lock);
        return copy_to_user(p->root_pt, arg, &in, sizeof(in)) ? 0 : -EFAULT;
    }
    default:
        return -ENOTTY;
    }
}

static int dsp_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    (void)vn;
    if (!snd_ready) {
        return -ENODEV;
    }
    struct process *p = proc_current();
    switch (req) {
    case VOSDSP_GET_VOLUME:
    case VOSDSP_SET_VOLUME:
        return snd_volume_ioctl(req, arg);
    case VOSDSP_GET_PARAMS: {
        struct vos_dsp_params out;
        spin_lock(&snd_lock);
        out = cur_params;
        spin_unlock(&snd_lock);
        return copy_to_user(p->root_pt, arg, &out, sizeof(out)) ? 0 : -EFAULT;
    }
    case VOSDSP_SET_PARAMS: {
        struct vos_dsp_params in;
        if (!copy_from_user(p->root_pt, &in, arg, sizeof(in))) {
            return -EFAULT;
        }
        uint32_t sample_bytes = 0;
        if (!map_rate(in.rate) || !map_format(in.format, &sample_bytes) ||
            in.channels < 1 || in.channels > 2) {
            return -EINVAL;
        }
        uint32_t frame_bytes = sample_bytes * in.channels;
        uint32_t period = in.period_bytes;
        if (period == 0 || period > MAX_PERIOD) {
            period = MAX_PERIOD;
        }
        period = (period / frame_bytes) * frame_bytes;
        if (period == 0) {
            period = frame_bytes;
        }
        in.period_bytes = period;

        spin_lock(&snd_lock);
        if (stream_started || partial_len > 0) {
            (void)drain_locked(false);
            stop_release_locked();
        }
        cur_params = in;
        spin_unlock(&snd_lock);
        return copy_to_user(p->root_pt, arg, &in, sizeof(in)) ? 0 : -EFAULT;
    }
    case VOSDSP_DRAIN: {
        spin_lock(&snd_lock);
        int err = drain_locked(true);
        spin_unlock(&snd_lock);
        return err;
    }
    case VOSDSP_RESET: {
        spin_lock(&snd_lock);
        stop_release_locked();
        spin_unlock(&snd_lock);
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static int mixer_open(struct vnode **vn, int flags)
{
    (void)vn;
    (void)flags;
    return snd_ready ? 0 : -ENODEV;
}

static int mixer_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    (void)vn;
    if (!snd_ready) {
        return -ENODEV;
    }
    return snd_volume_ioctl(req, arg);
}

static const struct vnode_ops dsp_ops = {
    .open = dsp_open,
    .close = dsp_close,
    .write = dsp_write,
    .ioctl = dsp_ioctl,
};

static const struct vnode_ops mixer_ops = {
    .open = mixer_open,
    .ioctl = mixer_ioctl,
};

bool virtio_snd_present(void)
{
    return snd_ready;
}

const struct vnode_ops *virtio_snd_dsp_ops(void)
{
    return &dsp_ops;
}

const struct vnode_ops *virtio_snd_mixer_ops(void)
{
    return &mixer_ops;
}

void virtio_snd_init(void)
{
    int slot = 0;
    if (!virtio_mmio_find(VIRTIO_DEV_SND, &slot, &snd)) {
        return;
    }
    if (!virtio_mmio_begin(&snd, 0)) {
        return;
    }
    num_streams = virtio_cfg_read32(&snd, 4);
    if (num_streams == 0) {
        printf("[WARN] virtio_snd: device reports 0 PCM streams\n");
        return;
    }
    if (num_streams > MAX_STREAMS) {
        num_streams = MAX_STREAMS;
    }

    if (!virtio_mmio_queue(&snd, VSND_Q_CTRL, 16, &ctrlq) ||
        !virtio_mmio_queue(&snd, VSND_Q_EVENT, 16, &eventq) ||
        !virtio_mmio_queue(&snd, VSND_Q_TX, 32, &txq) ||
        !virtio_mmio_queue(&snd, VSND_Q_RX, 16, &rxq)) {
        printf("[WARN] virtio_snd: failed to set up virtqueues\n");
        return;
    }

    paddr_t cpa = alloc_pages_try(1);
    if (!cpa) {
        return;
    }
    ctrl_page = (uint8_t *)(uintptr_t)cpa;
    memset(ctrl_page, 0, PAGE_SIZE);

    // One page per TX slot for DMA PCM data.
    for (int i = 0; i < TX_SLOTS; i++) {
        paddr_t bpa = alloc_pages_try(1);
        if (!bpa) {
            return;
        }
        tx_slots[i].buf = (uint8_t *)(uintptr_t)bpa;
        memset(tx_slots[i].buf, 0, PAGE_SIZE);
        tx_slots[i].in_flight = false;
    }

    virtio_mmio_set_irq(&snd, snd_irq, NULL);
    virtio_mmio_ready(&snd);

    // Query PCM streams and pick the first playback (output) stream.
    struct vsnd_query_info q;
    q.hdr.code = VSND_R_PCM_INFO;
    q.start_id = 0;
    q.count = num_streams;
    q.size = sizeof(struct vsnd_pcm_info);

    struct vsnd_pcm_info infos[MAX_STREAMS];
    memset(infos, 0, sizeof(infos));
    spin_lock(&snd_lock);
    uint32_t rc = ctrl_cmd_locked(&q, sizeof(q), infos, num_streams * sizeof(struct vsnd_pcm_info));
    playback_stream = 0;
    if (rc == VSND_S_OK) {
        for (uint32_t i = 0; i < num_streams; i++) {
            if (infos[i].direction == VSND_DIR_OUTPUT) {
                playback_stream = i;
                break;
            }
        }
    }
    reset_defaults_locked();
    spin_unlock(&snd_lock);

    snd_ready = true;
    printf("[INIT] VirtIO-snd ready: %u stream(s), playback=%u\n", num_streams, playback_stream);
}
