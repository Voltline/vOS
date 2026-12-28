// FILE: kernel/drivers/virtio_gpu.c
// VirtIO-GPU in 2D mode behind /dev/fb0 (Linux fbdev). The framebuffer is guest memory that
// backs a host resource; programs map it and draw, and the driver copies damaged rectangles to
// the display (TRANSFER_TO_HOST_2D, then RESOURCE_FLUSH) either on demand via VOSFB_FLUSH or
// about 30 times a second while /dev/fb0 is in use. Control and cursor queues are interrupt-
// driven after virtio_gpu_irq_ready(); VRAM is sized to the active mode and reallocated on
// mode changes. A 64x64 hardware cursor goes over the cursor queue.

#include "virtio_mmio.h"
#include "kernel.h"
#include "trace.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "trap.h"
#include "vfs.h"

#define CMD_GET_DISPLAY_INFO        0x0100U
#define CMD_RESOURCE_CREATE_2D      0x0101U
#define CMD_RESOURCE_UNREF          0x0102U
#define CMD_SET_SCANOUT             0x0103U
#define CMD_RESOURCE_FLUSH          0x0104U
#define CMD_TRANSFER_TO_HOST_2D     0x0105U
#define CMD_RESOURCE_ATTACH_BACKING 0x0106U
#define CMD_UPDATE_CURSOR           0x0300U
#define CMD_MOVE_CURSOR             0x0301U
#define RESP_OK_NODATA              0x1100U
#define RESP_OK_DISPLAY_INFO        0x1101U

#define FORMAT_B8G8R8A8 1U // Bytes B, G, R, A: 0xAARRGGBB as a little-endian word
#define FORMAT_B8G8R8X8 2U

#define EVENT_DISPLAY      1U
#define CFG_EVENTS_READ    0
#define CFG_EVENTS_CLEAR   4
#define CFG_NUM_CAPSETS    12
#define VIRTIO_GPU_F_VIRGL         (1U << 0)
#define VIRTIO_GPU_F_RESOURCE_BLOB (1U << 3)
#define VIRTIO_GPU_F_CONTEXT_INIT  (1U << 4)

#define FB_RESOURCE      1U
#define CURSOR_RESOURCE  2U
#define FB_RESOURCE_BACK 3U
#define CURSOR_SIZE      64U

// Maximum mode accepted by FBIOPUT_VSCREENINFO (room for a HiDPI desktop).
// Actual backing VRAM is allocated only for the active mode and resized on demand.
#define FB_MAX_W 3840U
#define FB_MAX_H 2400U

struct gpu_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t ring_idx;
    uint8_t pad[3];
};

struct gpu_rect {
    uint32_t x, y, w, h;
};

struct resp_display_info {
    struct gpu_hdr hdr;
    struct {
        struct gpu_rect r;
        uint32_t enabled;
        uint32_t flags;
    } pmodes[16];
};

struct cmd_create_2d {
    struct gpu_hdr hdr;
    uint32_t resource_id, format, width, height;
};

struct cmd_unref {
    struct gpu_hdr hdr;
    uint32_t resource_id, padding;
};

struct cmd_set_scanout {
    struct gpu_hdr hdr;
    struct gpu_rect r;
    uint32_t scanout_id, resource_id;
};

struct cmd_flush {
    struct gpu_hdr hdr;
    struct gpu_rect r;
    uint32_t resource_id, padding;
};

struct cmd_transfer_2d {
    struct gpu_hdr hdr;
    struct gpu_rect r;
    uint64_t offset;
    uint32_t resource_id, padding;
};

struct cmd_attach_backing {
    struct gpu_hdr hdr;
    uint32_t resource_id, nr_entries;
    uint64_t addr;
    uint32_t length, padding;
};

struct cmd_attach_backing_hdr {
    struct gpu_hdr hdr;
    uint32_t resource_id, nr_entries;
};

struct gpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
};

struct cmd_cursor {
    struct gpu_hdr hdr;
    uint32_t scanout_id, x, y, padding;
    uint32_t resource_id, hot_x, hot_y, padding2;
};

// Linux <linux/fb.h>
#define FBIOGET_VSCREENINFO 0x4600UL
#define FBIOPUT_VSCREENINFO 0x4601UL
#define FBIOGET_FSCREENINFO 0x4602UL
#define FBIOPAN_DISPLAY     0x4606UL
#define FBIOBLANK           0x4611UL
#define FBIO_WAITFORVSYNC   0x40044620UL
// vOS additions (<vos/fb.h>)
#define VOSFB_CURSOR_IMAGE  0x5610UL // struct vosfb_cursor_image
#define VOSFB_CURSOR_MOVE   0x5611UL // struct vosfb_cursor_pos
#define VOSFB_DISPLAY_SIZE  0x5612UL // uint32_t[2]: the size the display asks for
#define VOSFB_FLUSH         0x5613UL // struct vosfb_flush: damage-rect transfer/flush + completion seq
#define VOSFB_FLUSH_ASYNC   1U
#define VOSFB_GET_MODES     0x5614UL // struct vosfb_modes: supported framebuffer modes
#define VOSFB_MAX_MODES     16U
#define VOSFB_MODE_PREFERRED (1U << 0)
#define VOSFB_MODE_CURRENT   (1U << 1)
#define VOSFB_FLUSH_TIMES    0x5615UL // struct vosfb_flush_times: drain flush/fence timestamps
#define VOSFB_MAX_FLUSH_TIMES 64U
#define VOSFB_FLUSH_TIME_3D  (1U << 0)
#define VOSFB_FLIP           0x5616UL // struct vosfb_flip: double-buffered scanout page flip
#define VOSFB_FLIP_ASYNC     (1U << 0)
#define VOSFB_FLIP_QUERY     (1U << 1)

struct vosfb_flip {
    uint32_t buffer;
    uint32_t x, y, w, h;
    uint32_t flags;
    uint32_t seq;
    uint32_t completed_seq;
    uint32_t buf_stride;
};

struct vosfb_flush_time {
    uint32_t seq;
    uint32_t pixels;
    uint64_t submit_ns;
    uint64_t done_ns;
    uint32_t flags;
    uint32_t reserved;
};

struct vosfb_flush_times {
    uint32_t count;
    uint32_t dropped;
    struct vosfb_flush_time entries[VOSFB_MAX_FLUSH_TIMES];
};

struct vosfb_flush {
    uint32_t x, y, w, h;
    uint32_t flags;
    uint32_t seq;
    uint32_t completed_seq;
};

struct vosfb_mode {
    uint32_t width;
    uint32_t height;
    uint32_t flags;
};

struct vosfb_modes {
    uint32_t count;
    uint32_t reserved;
    struct vosfb_mode modes[VOSFB_MAX_MODES];
};

struct fb_bitfield {
    uint32_t offset, length, msb_right;
};

struct fb_var_screeninfo {
    uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset, bits_per_pixel, grayscale;
    struct fb_bitfield red, green, blue, transp;
    uint32_t nonstd, activate, height, width, accel_flags, pixclock, left_margin, right_margin;
    uint32_t upper_margin, lower_margin, hsync_len, vsync_len, sync, vmode, rotate, colorspace;
    uint32_t reserved[4];
};

struct fb_fix_screeninfo {
    char id[16];
    unsigned long smem_start;
    uint32_t smem_len, type, type_aux, visual;
    uint16_t xpanstep, ypanstep, ywrapstep;
    uint32_t line_length;
    unsigned long mmio_start;
    uint32_t mmio_len, accel;
    uint16_t capabilities, reserved[2];
};

struct vosfb_cursor_image {
    uint32_t hot_x, hot_y;
    uint32_t pixels[CURSOR_SIZE * CURSOR_SIZE]; // 0xAARRGGBB
};

struct vosfb_cursor_pos {
    int32_t x, y;
    uint32_t visible;
};

// Control queue (size 64) descriptor layout:
//   0..11:  GPU_SYNC_SLOTS (4) x 3 descriptors per synchronous command (req1 + [req2] + resp)
//   16..47: GPU_FLUSH_SLOTS (8) x 4 descriptors per async frame flush (xfer + resp, flush + resp)
//   48..53: GPU_3D_ASYNC_SLOTS (2) x 3 descriptors per async 3D submit (req1 + req2 + resp)
#define GPU_SYNC_SLOTS      4U
#define GPU_SYNC_DESC_BASE  0U
#define GPU_SYNC_DESCS      3U
#define GPU_SYNC_STRIDE     640U // 128 B req + 512 B resp (fits 408 B resp_display_info)
#define GPU_SYNC_REQ_MAX    128U
#define GPU_SYNC_RESP_OFF   128U
#define GPU_SYNC_RESP_MAX   512U

#define GPU_FLUSH_SLOTS     8U
#define GPU_FLUSH_DESC_BASE 16U
#define GPU_FLUSH_DESCS     4U
#define GPU_FLUSH_STRIDE    256U // xfer(0) + xfer_resp(64) + flush(128) + flush_resp(192)

#define GPU_3D_ASYNC_SLOTS     2U
#define GPU_3D_ASYNC_DESC_BASE 48U
#define GPU_3D_ASYNC_DESCS     3U

struct gpu_sync_slot {
    bool in_use;
    bool done;
    uint16_t head;
};

struct gpu_flush_slot {
    uint32_t seq;
    uint32_t pixels;
    uint64_t submit_ns;
    uint8_t remaining;
    bool done;
};

struct gpu_3d_async_slot {
    uint64_t fence_id;
    uint64_t submit_ns;
    bool done;
};

struct gpu_wakes {
    uint32_t sync_mask;
    bool sync_slot;
    bool flush_seq;
    bool flush_slot;
    bool gpu3d_slot;
    bool gpu3d_fence;
    bool cursor;
    bool display;
};

struct fb_backing {
    bool contig;
    paddr_t contig_pa;
    paddr_t *pages;
    size_t nr_pages;
};

static struct virtio_dev gpu;
static struct virtq ctrlq;
static struct virtq cursorq;
static bool gpu_ready;
static bool gpu_has_virgl;
static bool gpu_has_blob;
static bool gpu_has_ctx_init;
static bool gpu_irq_enabled;

// Locking order: gpu_mutex -> gpu_q_lock.
// gpu_mutex serializes process-context ioctls/reads/writes/mode switches and never runs in IRQ
// context or virtio_gpu_tick() or fb_get_page().
// gpu_q_lock is a leaf spinlock covering rings, slot tables, mode metadata, and cursor state.
static struct mutex gpu_mutex = MUTEX_INIT("virtio_gpu_io");
static struct spinlock gpu_q_lock = SPINLOCK_INIT("virtio_gpu");

static struct gpu_sync_slot sync_slots[GPU_SYNC_SLOTS];
static struct gpu_flush_slot flush_slots[GPU_FLUSH_SLOTS];
static struct gpu_3d_async_slot gpu3d_async_slots[GPU_3D_ASYNC_SLOTS];
static uint32_t gpu3d_async_head;
static uint32_t gpu3d_async_tail;
static uint64_t gpu3d_completed_fence;
static int gpu3d_async_slot_wait;
static int gpu3d_fence_wait;
static int sync_slot_wait;
static int flush_slot_wait;
static int cursor_wait;

static uint8_t *sync_cmd_page;
static uint8_t *flush_cmd_page;

static struct fb_backing fb_back;
static uint32_t fb_w, fb_h;
static uint32_t fb_buf_stride;       // Page-aligned byte size of one scanout buffer
static uint32_t active_fb_buf;       // 0 -> FB_RESOURCE, 1 -> FB_RESOURCE_BACK
static bool fb_buf_dirty_full[2] = {false, true};
static bool mode_changing;
static paddr_t cursor_mem;

static uint32_t scanout_res = FB_RESOURCE; // FB_RESOURCE, or a 3D resource of /dev/vosgpu
static uint32_t flush_head;
static uint32_t flush_tail;
static uint32_t flush_seq;
static uint32_t flush_completed_seq;
static struct vosfb_flush_time flush_time_ring[VOSFB_MAX_FLUSH_TIMES];
static uint32_t flush_time_head;
static uint32_t flush_time_count;
static uint32_t flush_time_dropped;
static struct vosfb_flush_times ioctl_ft_buf; // guarded by gpu_mutex
static bool explicit_flush; // Caller drives flushes via VOSFB_FLUSH; skip 30 Hz full-screen tick
static uint16_t cursor_next;
static int cursor_inflight;
static uint32_t cursor_hot_x, cursor_hot_y;
static bool cursor_shown;
static bool cursor_stale; // New image since last shown: MOVE_CURSOR would keep the old one
static bool display_changed; // Host asked for another size
static uint32_t want_w, want_h;
static uint64_t last_flush_tick;
static bool fb_dirty; // Written by write(); push it even if nobody keeps /dev/fb0 open
static struct vnode *fb_node;
static int fb_idle_refs; // References that devfs itself holds

static bool can_sleep_locked(void)
{
    struct cpu *c = smp_cpu();
    struct process *p = proc_current();
    return gpu_irq_enabled && c->intena && c->noff == 1 && !c->in_irq &&
           p != NULL && p != c->idle;
}

static bool any_wakes(const struct gpu_wakes *w)
{
    return w->sync_mask || w->sync_slot || w->flush_seq || w->flush_slot ||
           w->gpu3d_slot || w->gpu3d_fence || w->cursor || w->display;
}

static void deliver_wakes(const struct gpu_wakes *w)
{
    if (w->sync_mask) {
        for (uint32_t i = 0; i < GPU_SYNC_SLOTS; i++) {
            if (w->sync_mask & (1U << i)) {
                proc_wakeup(&sync_slots[i]);
            }
        }
    }
    if (w->sync_slot) {
        proc_wakeup(&sync_slot_wait);
    }
    if (w->flush_seq) {
        proc_wakeup(&flush_completed_seq);
    }
    if (w->flush_slot) {
        proc_wakeup(&flush_slot_wait);
    }
    if (w->gpu3d_slot) {
        proc_wakeup(&gpu3d_async_slot_wait);
    }
    if (w->gpu3d_fence) {
        proc_wakeup(&gpu3d_fence_wait);
    }
    if (w->cursor) {
        proc_wakeup(&cursor_wait);
    }
    if (w->display) {
        proc_wakeup_io(&display_changed);
    }
}

static void hdr(void *cmd, uint32_t type)
{
    struct gpu_hdr *h = (struct gpu_hdr *)cmd;
    memset(h, 0, sizeof(*h));
    h->type = type;
}

static void record_flush_time_locked(uint32_t seq, uint32_t pixels, uint64_t submit_ns,
                                     uint64_t done_ns, uint32_t flags)
{
    uint32_t idx;
    if (flush_time_count == VOSFB_MAX_FLUSH_TIMES) {
        idx = flush_time_head;
        flush_time_head = (flush_time_head + 1U) % VOSFB_MAX_FLUSH_TIMES;
        flush_time_dropped++;
    } else {
        idx = (flush_time_head + flush_time_count) % VOSFB_MAX_FLUSH_TIMES;
        flush_time_count++;
    }
    flush_time_ring[idx].seq = seq;
    flush_time_ring[idx].pixels = pixels;
    flush_time_ring[idx].submit_ns = submit_ns;
    flush_time_ring[idx].done_ns = done_ns;
    flush_time_ring[idx].flags = flags;
    flush_time_ring[idx].reserved = 0U;
}

void virtio_gpu_record_flush_time(uint32_t seq, uint32_t pixels, uint64_t submit_ns,
                                  uint64_t done_ns, uint32_t flags)
{
    spin_lock(&gpu_q_lock);
    record_flush_time_locked(seq, pixels, submit_ns, done_ns, flags);
    spin_unlock(&gpu_q_lock);
}

static void reap_locked(struct gpu_wakes *wakes)
{
    uint32_t id;
    while (virtq_pop(&ctrlq, &id, NULL)) {
        if (id < GPU_SYNC_DESC_BASE + GPU_SYNC_SLOTS * GPU_SYNC_DESCS) {
            uint32_t s = (id - GPU_SYNC_DESC_BASE) / GPU_SYNC_DESCS;
            sync_slots[s].done = true;
            wakes->sync_mask |= (1U << s);
        } else if (id >= GPU_FLUSH_DESC_BASE &&
                   id < GPU_FLUSH_DESC_BASE + GPU_FLUSH_SLOTS * GPU_FLUSH_DESCS) {
            uint32_t s = (id - GPU_FLUSH_DESC_BASE) / GPU_FLUSH_DESCS;
            if (flush_slots[s].remaining > 0) {
                flush_slots[s].remaining--;
            }
            if (flush_slots[s].remaining == 0) {
                flush_slots[s].done = true;
            }
        } else if (id >= GPU_3D_ASYNC_DESC_BASE &&
                   id < GPU_3D_ASYNC_DESC_BASE + GPU_3D_ASYNC_SLOTS * GPU_3D_ASYNC_DESCS) {
            uint32_t s = (id - GPU_3D_ASYNC_DESC_BASE) / GPU_3D_ASYNC_DESCS;
            gpu3d_async_slots[s].done = true;
        }
    }
    while (flush_head != flush_tail) {
        uint32_t s = flush_head % GPU_FLUSH_SLOTS;
        if (!flush_slots[s].done) {
            break;
        }
        flush_slots[s].done = false;
        record_flush_time_locked(flush_slots[s].seq, flush_slots[s].pixels,
                                 flush_slots[s].submit_ns, monotonic_ns(), 0U);
        TRACE(TRACE_FB_DONE, flush_slots[s].seq, 0, 0);
        __atomic_store_n(&flush_completed_seq, flush_slots[s].seq, __ATOMIC_RELEASE);
        flush_head++;
        wakes->flush_seq = true;
        wakes->flush_slot = true;
    }
    while (gpu3d_async_head != gpu3d_async_tail) {
        uint32_t s = gpu3d_async_head % GPU_3D_ASYNC_SLOTS;
        if (!gpu3d_async_slots[s].done) {
            break;
        }
        gpu3d_async_slots[s].done = false;
        uint64_t fid = gpu3d_async_slots[s].fence_id;
        record_flush_time_locked((uint32_t)fid, 0U, gpu3d_async_slots[s].submit_ns,
                                 monotonic_ns(), VOSFB_FLUSH_TIME_3D);
        __atomic_store_n(&gpu3d_completed_fence, fid, __ATOMIC_RELEASE);
        gpu3d_async_head++;
        wakes->gpu3d_slot = true;
        wakes->gpu3d_fence = true;
    }
    while (virtq_pop(&cursorq, &id, NULL)) {
        if (cursor_inflight > 0) {
            cursor_inflight--;
        }
        wakes->cursor = true;
    }
}

static void gpu_irq_handler(void *arg)
{
    (void)arg;
    struct gpu_wakes wakes = {0};

    spin_lock(&gpu_q_lock);
    uint32_t isr = virtio_mmio_ack(&gpu);
    if (!isr) {
        spin_unlock(&gpu_q_lock);
        return;
    }
    if (isr & 2U) {
        uint32_t events = virtio_cfg_read32(&gpu, CFG_EVENTS_READ);
        if (events) {
            virtio_cfg_write32(&gpu, CFG_EVENTS_CLEAR, events);
            if (events & EVENT_DISPLAY) {
                display_changed = true;
                wakes.display = true;
            }
        }
    }
    reap_locked(&wakes);
    spin_unlock(&gpu_q_lock);

    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
}

static void chain2(uint16_t head, paddr_t req_pa, uint32_t req_len, paddr_t resp_pa, uint32_t resp_len)
{
    ctrlq.desc[head] = (struct vring_desc){(uint64_t)req_pa, req_len, VRING_DESC_F_NEXT,
                                           (uint16_t)(head + 1)};
    ctrlq.desc[head + 1] = (struct vring_desc){(uint64_t)resp_pa, resp_len, VRING_DESC_F_WRITE, 0};
    virtq_push(&ctrlq, head);
}

static void chain3(uint16_t head, paddr_t req1_pa, uint32_t req1_len,
                   paddr_t req2_pa, uint32_t req2_len, paddr_t resp_pa, uint32_t resp_len)
{
    ctrlq.desc[head] = (struct vring_desc){(uint64_t)req1_pa, req1_len, VRING_DESC_F_NEXT,
                                           (uint16_t)(head + 1)};
    ctrlq.desc[head + 1] = (struct vring_desc){(uint64_t)req2_pa, req2_len, VRING_DESC_F_NEXT,
                                               (uint16_t)(head + 2)};
    ctrlq.desc[head + 2] = (struct vring_desc){(uint64_t)resp_pa, resp_len, VRING_DESC_F_WRITE, 0};
    virtq_push(&ctrlq, head);
}

static int acquire_sync_slot_locked(struct gpu_wakes *wakes)
{
    for (;;) {
        for (uint32_t i = 0; i < GPU_SYNC_SLOTS; i++) {
            if (!sync_slots[i].in_use) {
                sync_slots[i].in_use = true;
                sync_slots[i].done = false;
                return (int)i;
            }
        }
        reap_locked(wakes);
        if (any_wakes(wakes)) {
            struct gpu_wakes pending = *wakes;
            memset(wakes, 0, sizeof(*wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&sync_slot_wait, &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
}

static void wait_sync_slot(int s)
{
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    while (!sync_slots[s].done) {
        reap_locked(&wakes);
        if (sync_slots[s].done) {
            break;
        }
        if (any_wakes(&wakes)) {
            struct gpu_wakes pending = wakes;
            memset(&wakes, 0, sizeof(wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&sync_slots[s], &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    sync_slots[s].in_use = false;
    wakes.sync_slot = true;
    spin_unlock(&gpu_q_lock);
    deliver_wakes(&wakes);
}

static uint32_t submit_sync_pa(paddr_t req1_pa, uint32_t req1_len,
                               paddr_t req2_pa, uint32_t req2_len,
                               paddr_t resp_pa, uint32_t resp_len)
{
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    int s = acquire_sync_slot_locked(&wakes);
    uint16_t head = sync_slots[s].head;
    if (req2_len > 0) {
        chain3(head, req1_pa, req1_len, req2_pa, req2_len, resp_pa, resp_len);
    } else {
        chain2(head, req1_pa, req1_len, resp_pa, resp_len);
    }
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
    virtio_mmio_notify(&gpu, 0);
    wait_sync_slot(s);
    return ((const struct gpu_hdr *)(uintptr_t)resp_pa)->type;
}

static uint32_t command_sync_buf(const void *req, uint32_t req_len,
                                 paddr_t req2_pa, uint32_t req2_len,
                                 void *resp_out, uint32_t resp_len)
{
    if (req_len > GPU_SYNC_REQ_MAX || resp_len > GPU_SYNC_RESP_MAX) {
        return 0;
    }
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    int s = acquire_sync_slot_locked(&wakes);
    uint8_t *slot_base = sync_cmd_page + (size_t)s * GPU_SYNC_STRIDE;
    uint8_t *req_buf = slot_base;
    uint8_t *resp_buf = slot_base + GPU_SYNC_RESP_OFF;
    uint16_t head = sync_slots[s].head;
    memcpy(req_buf, req, req_len);
    memset(resp_buf, 0, resp_len);
    if (req2_len > 0) {
        chain3(head, (paddr_t)(uintptr_t)req_buf, req_len,
               req2_pa, req2_len,
               (paddr_t)(uintptr_t)resp_buf, resp_len);
    } else {
        chain2(head, (paddr_t)(uintptr_t)req_buf, req_len,
               (paddr_t)(uintptr_t)resp_buf, resp_len);
    }
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
    virtio_mmio_notify(&gpu, 0);

    // Wait while holding slot ownership so resp_buf stays private until we copy it out.
    struct gpu_wakes done_wakes = {0};
    spin_lock(&gpu_q_lock);
    while (!sync_slots[s].done) {
        reap_locked(&done_wakes);
        if (sync_slots[s].done) {
            break;
        }
        if (any_wakes(&done_wakes)) {
            struct gpu_wakes pending = done_wakes;
            memset(&done_wakes, 0, sizeof(done_wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&sync_slots[s], &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&done_wakes)) {
        deliver_wakes(&done_wakes);
    }

    uint32_t type = ((const struct gpu_hdr *)resp_buf)->type;
    if (resp_out) {
        memcpy(resp_out, resp_buf, resp_len);
    }

    struct gpu_wakes rel_wakes = {0};
    spin_lock(&gpu_q_lock);
    sync_slots[s].in_use = false;
    rel_wakes.sync_slot = true;
    spin_unlock(&gpu_q_lock);
    deliver_wakes(&rel_wakes);
    return type;
}

static uint32_t command_sync(const void *req, uint32_t req_len, uint32_t resp_len)
{
    return command_sync_buf(req, req_len, 0, 0, NULL, resp_len);
}

static inline uint32_t active_fb_res(void)
{
    return active_fb_buf ? FB_RESOURCE_BACK : FB_RESOURCE;
}

static bool fill_and_push_flush_locked(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                       uint32_t *seq_out)
{
    if (w == 0 || h == 0) {
        x = 0;
        y = 0;
        w = fb_w;
        h = fb_h;
    } else {
        if (x >= fb_w || y >= fb_h) {
            if (seq_out) {
                *seq_out = flush_seq;
            }
            return false;
        }
        if (w > fb_w - x) {
            w = fb_w - x;
        }
        if (h > fb_h - y) {
            h = fb_h - y;
        }
    }
    uint32_t s = flush_tail % GPU_FLUSH_SLOTS;
    uint32_t seq = ++flush_seq;
    flush_slots[s].seq = seq;
    flush_slots[s].pixels = w * h;
    flush_slots[s].submit_ns = monotonic_ns();
    flush_slots[s].remaining = 2;
    flush_slots[s].done = false;
    flush_tail++;

    uint8_t *base = flush_cmd_page + (size_t)s * GPU_FLUSH_STRIDE;
    struct cmd_transfer_2d *t = (struct cmd_transfer_2d *)base;
    struct gpu_hdr *tresp = (struct gpu_hdr *)(base + 64);
    struct cmd_flush *f = (struct cmd_flush *)(base + 128);
    struct gpu_hdr *fresp = (struct gpu_hdr *)(base + 192);

    uint32_t res = active_fb_res();
    hdr(t, CMD_TRANSFER_TO_HOST_2D);
    t->r = (struct gpu_rect){x, y, w, h};
    t->offset = ((uint64_t)y * fb_w + x) * 4ULL;
    t->resource_id = res;
    t->padding = 0;
    memset(tresp, 0, sizeof(*tresp));

    hdr(f, CMD_RESOURCE_FLUSH);
    f->r = (struct gpu_rect){x, y, w, h};
    f->resource_id = res;
    f->padding = 0;
    memset(fresp, 0, sizeof(*fresp));

    uint16_t head = (uint16_t)(GPU_FLUSH_DESC_BASE + s * GPU_FLUSH_DESCS);
    TRACE(TRACE_FB_SUBMIT, seq, w, h);
    chain2(head, (paddr_t)(uintptr_t)t, sizeof(*t), (paddr_t)(uintptr_t)tresp, sizeof(*tresp));
    chain2((uint16_t)(head + 2), (paddr_t)(uintptr_t)f, sizeof(*f),
           (paddr_t)(uintptr_t)fresp, sizeof(*fresp));
    if (seq_out) {
        *seq_out = seq;
    }
    return true;
}

static bool queue_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t *seq_out)
{
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    while (flush_tail - flush_head >= GPU_FLUSH_SLOTS) {
        reap_locked(&wakes);
        if (flush_tail - flush_head < GPU_FLUSH_SLOTS) {
            break;
        }
        if (any_wakes(&wakes)) {
            struct gpu_wakes pending = wakes;
            memset(&wakes, 0, sizeof(wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&flush_slot_wait, &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    bool queued = fill_and_push_flush_locked(x, y, w, h, seq_out);
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
    if (queued) {
        virtio_mmio_notify(&gpu, 0);
    }
    return queued;
}

static void wait_flush_seq(uint32_t target_seq)
{
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    while ((int32_t)(flush_completed_seq - target_seq) < 0) {
        reap_locked(&wakes);
        if ((int32_t)(flush_completed_seq - target_seq) >= 0) {
            break;
        }
        if (any_wakes(&wakes)) {
            struct gpu_wakes pending = wakes;
            memset(&wakes, 0, sizeof(wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&flush_completed_seq, &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
}

static void wait_all_flushes(void)
{
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    while (flush_head != flush_tail) {
        reap_locked(&wakes);
        if (flush_head == flush_tail) {
            break;
        }
        if (any_wakes(&wakes)) {
            struct gpu_wakes pending = wakes;
            memset(&wakes, 0, sizeof(wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&flush_completed_seq, &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
}

static bool query_display(uint32_t *w, uint32_t *h)
{
    struct gpu_hdr req;
    struct resp_display_info info;
    hdr(&req, CMD_GET_DISPLAY_INFO);
    if (command_sync_buf(&req, sizeof(req), 0, 0, &info, sizeof(info)) != RESP_OK_DISPLAY_INFO) {
        return false;
    }
    if (!info.pmodes[0].enabled || info.pmodes[0].r.w == 0 || info.pmodes[0].r.h == 0) {
        return false;
    }
    *w = info.pmodes[0].r.w;
    *h = info.pmodes[0].r.h;
    return true;
}

static void fb_free_backing(struct fb_backing *b)
{
    if (b->contig && b->contig_pa) {
        free_pages(b->contig_pa, b->nr_pages);
    } else if (b->pages) {
        for (size_t i = 0; i < b->nr_pages; i++) {
            if (b->pages[i]) {
                free_page(b->pages[i]);
            }
        }
        kfree(b->pages);
    }
    memset(b, 0, sizeof(*b));
}

// Allocate zeroed backing pages for a mode. Called outside all locks.
static bool fb_alloc_backing(size_t nr_pages, struct fb_backing *out)
{
    memset(out, 0, sizeof(*out));
    out->nr_pages = nr_pages;
    // Prefer 2 MiB-aligned contiguous memory so /dev/fb0 can map with huge pages.
    out->contig_pa = alloc_pages_aligned_try(nr_pages, HUGE_PAGE_SIZE);
    if (!out->contig_pa) {
        out->contig_pa = alloc_pages_try(nr_pages);
    }
    if (out->contig_pa) {
        out->contig = true;
        return true;
    }
    out->pages = (paddr_t *)kzalloc(nr_pages * sizeof(paddr_t));
    if (!out->pages) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    for (size_t i = 0; i < nr_pages; i++) {
        out->pages[i] = alloc_pages_try(1);
        if (!out->pages[i]) {
            fb_free_backing(out);
            return false;
        }
    }
    return true;
}

static bool attach_backing_slice(uint32_t res_id, const struct fb_backing *b,
                                 size_t page_off, size_t page_cnt, uint32_t byte_len)
{
    if (b->contig) {
        struct cmd_attach_backing a;
        hdr(&a, CMD_RESOURCE_ATTACH_BACKING);
        a.resource_id = res_id;
        a.nr_entries = 1;
        a.addr = b->contig_pa + (paddr_t)(page_off * PAGE_SIZE);
        a.length = byte_len;
        a.padding = 0;
        return command_sync(&a, sizeof(a), sizeof(struct gpu_hdr)) == RESP_OK_NODATA;
    }
    size_t entries_bytes = page_cnt * sizeof(struct gpu_mem_entry);
    size_t entry_pages = align_up(entries_bytes, PAGE_SIZE) / PAGE_SIZE;
    paddr_t entries_pa = alloc_pages_try(entry_pages);
    if (!entries_pa) {
        return false;
    }
    struct gpu_mem_entry *ents = (struct gpu_mem_entry *)(uintptr_t)entries_pa;
    for (size_t i = 0; i < page_cnt; i++) {
        ents[i].addr = (uint64_t)b->pages[page_off + i];
        ents[i].length = (uint32_t)PAGE_SIZE;
        ents[i].padding = 0;
    }
    struct cmd_attach_backing_hdr ah;
    hdr(&ah, CMD_RESOURCE_ATTACH_BACKING);
    ah.resource_id = res_id;
    ah.nr_entries = (uint32_t)page_cnt;
    uint32_t r = command_sync_buf(&ah, sizeof(ah), entries_pa, (uint32_t)entries_bytes,
                                  NULL, sizeof(struct gpu_hdr));
    free_pages(entries_pa, entry_pages);
    return r == RESP_OK_NODATA;
}

// Create both scanout resources (front/back) at `w` x `h` over `b` and show buffer 0.
static bool set_mode_on_host(uint32_t w, uint32_t h, const struct fb_backing *b, bool replace)
{
    if (replace) {
        struct cmd_set_scanout off;
        hdr(&off, CMD_SET_SCANOUT);
        off.r = (struct gpu_rect){0, 0, 0, 0};
        off.scanout_id = 0;
        off.resource_id = 0;
        command_sync(&off, sizeof(off), sizeof(struct gpu_hdr));
        struct cmd_unref u;
        hdr(&u, CMD_RESOURCE_UNREF);
        u.resource_id = FB_RESOURCE;
        u.padding = 0;
        command_sync(&u, sizeof(u), sizeof(struct gpu_hdr));
        hdr(&u, CMD_RESOURCE_UNREF);
        u.resource_id = FB_RESOURCE_BACK;
        u.padding = 0;
        command_sync(&u, sizeof(u), sizeof(struct gpu_hdr));
    }
    size_t buf_pages = align_up((size_t)w * h * 4, PAGE_SIZE) / PAGE_SIZE;
    uint32_t byte_len = w * h * 4U;

    struct cmd_create_2d c;
    hdr(&c, CMD_RESOURCE_CREATE_2D);
    c.resource_id = FB_RESOURCE;
    c.format = FORMAT_B8G8R8X8;
    c.width = w;
    c.height = h;
    if (command_sync(&c, sizeof(c), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    if (!attach_backing_slice(FB_RESOURCE, b, 0, buf_pages, byte_len)) {
        return false;
    }

    hdr(&c, CMD_RESOURCE_CREATE_2D);
    c.resource_id = FB_RESOURCE_BACK;
    c.format = FORMAT_B8G8R8X8;
    c.width = w;
    c.height = h;
    if (command_sync(&c, sizeof(c), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    if (!attach_backing_slice(FB_RESOURCE_BACK, b, buf_pages, buf_pages, byte_len)) {
        return false;
    }

    struct cmd_set_scanout s;
    hdr(&s, CMD_SET_SCANOUT);
    s.r = (struct gpu_rect){0, 0, w, h};
    s.scanout_id = 0;
    s.resource_id = FB_RESOURCE;
    if (command_sync(&s, sizeof(s), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    spin_lock(&gpu_q_lock);
    active_fb_buf = 0U;
    fb_buf_dirty_full[0] = false;
    fb_buf_dirty_full[1] = true;
    spin_unlock(&gpu_q_lock);
    __atomic_store_n(&scanout_res, FB_RESOURCE, __ATOMIC_RELEASE);
    return true;
}

static bool cursor_init(void)
{
    cursor_mem = alloc_pages(CURSOR_SIZE * CURSOR_SIZE * 4 / PAGE_SIZE);
    struct cmd_create_2d c;
    hdr(&c, CMD_RESOURCE_CREATE_2D);
    c.resource_id = CURSOR_RESOURCE;
    c.format = FORMAT_B8G8R8A8;
    c.width = CURSOR_SIZE;
    c.height = CURSOR_SIZE;
    if (command_sync(&c, sizeof(c), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    struct cmd_attach_backing a;
    hdr(&a, CMD_RESOURCE_ATTACH_BACKING);
    a.resource_id = CURSOR_RESOURCE;
    a.nr_entries = 1;
    a.addr = cursor_mem;
    a.length = CURSOR_SIZE * CURSOR_SIZE * 4;
    a.padding = 0;
    return command_sync(&a, sizeof(a), sizeof(struct gpu_hdr)) == RESP_OK_NODATA;
}

void virtio_gpu_init(void)
{
    int slot = 0;
    uint32_t want_feats = VIRTIO_GPU_F_VIRGL | VIRTIO_GPU_F_RESOURCE_BLOB | VIRTIO_GPU_F_CONTEXT_INIT;
    if (!virtio_mmio_find(VIRTIO_DEV_GPU, &slot, &gpu) || !virtio_mmio_begin(&gpu, want_feats) ||
        !virtio_mmio_queue(&gpu, 0, 64, &ctrlq) || !virtio_mmio_queue(&gpu, 1, 16, &cursorq)) {
        return;
    }
    if (ctrlq.size < GPU_3D_ASYNC_DESC_BASE + GPU_3D_ASYNC_SLOTS * GPU_3D_ASYNC_DESCS) {
        return;
    }
    uint32_t dev_feats = virtio_mmio_device_features(&gpu);
    gpu_has_virgl = (dev_feats & VIRTIO_GPU_F_VIRGL) != 0;
    gpu_has_blob = (dev_feats & VIRTIO_GPU_F_RESOURCE_BLOB) != 0;
    gpu_has_ctx_init = (dev_feats & VIRTIO_GPU_F_CONTEXT_INIT) != 0;
    // Start with notifications suppressed until arch_irq_init_cpu() runs; virtio_gpu_irq_ready()
    // switches both queues to interrupt-driven mode.
    ctrlq.avail[0] = 1; // VRING_AVAIL_F_NO_INTERRUPT
    cursorq.avail[0] = 1;
    virtio_mmio_ready(&gpu);

    sync_cmd_page = (uint8_t *)(uintptr_t)alloc_page();
    flush_cmd_page = (uint8_t *)(uintptr_t)alloc_page();
    for (uint32_t i = 0; i < GPU_SYNC_SLOTS; i++) {
        sync_slots[i].in_use = false;
        sync_slots[i].done = false;
        sync_slots[i].head = (uint16_t)(GPU_SYNC_DESC_BASE + i * GPU_SYNC_DESCS);
    }

    uint32_t w = 1280;
    uint32_t h = 800;
    query_display(&w, &h);
    w = w > FB_MAX_W ? FB_MAX_W : w;
    h = h > FB_MAX_H ? FB_MAX_H : h;

    size_t buf_stride = align_up((size_t)w * h * 4, PAGE_SIZE);
    size_t nr_pages = (buf_stride / PAGE_SIZE) * 2U;
    struct fb_backing b;
    bool ok = fb_alloc_backing(nr_pages, &b);
    if (ok) {
        ok = set_mode_on_host(w, h, &b, false) && cursor_init();
        if (!ok) {
            fb_free_backing(&b);
        }
    }
    if (!ok) {
        printf("[INIT] VirtIO-GPU: setup failed\n");
        return;
    }

    spin_lock(&gpu_q_lock);
    fb_back = b;
    fb_w = w;
    fb_h = h;
    fb_buf_stride = (uint32_t)buf_stride;
    want_w = w;
    want_h = h;
    spin_unlock(&gpu_q_lock);

    uint32_t seq = 0;
    if (queue_flush_rect(0, 0, w, h, &seq)) {
        wait_flush_seq(seq); // Show a black screen instead of QEMU's "not initialized" text
    }

    gpu_ready = true;
    printf("[INIT] VirtIO-GPU ready: %ux%u framebuffer on /dev/fb0\n", fb_w, fb_h);
    if (gpu_has_virgl) {
        virtio_gpu_3d_init();
    }
}

void virtio_gpu_irq_ready(void)
{
    if (!gpu_ready || gpu_irq_enabled) {
        return;
    }
    virtio_mmio_set_irq(&gpu, gpu_irq_handler, NULL);

    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    ctrlq.avail[0] = 0;
    cursorq.avail[0] = 0;
    arch_io_mb();
    gpu_irq_enabled = true;
    uint32_t events = virtio_cfg_read32(&gpu, CFG_EVENTS_READ);
    if (events) {
        virtio_cfg_write32(&gpu, CFG_EVENTS_CLEAR, events);
        if (events & EVENT_DISPLAY) {
            display_changed = true;
            wakes.display = true;
        }
    }
    reap_locked(&wakes);
    spin_unlock(&gpu_q_lock);

    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
}

bool virtio_gpu_has_3d(void)
{
    return gpu_ready && gpu_has_virgl;
}

bool virtio_gpu_has_blob(void)
{
    return gpu_ready && gpu_has_blob;
}

bool virtio_gpu_has_ctx_init(void)
{
    return gpu_ready && gpu_has_ctx_init;
}

uint32_t virtio_gpu_num_capsets(void)
{
    return gpu_has_virgl ? virtio_cfg_read32(&gpu, CFG_NUM_CAPSETS) : 0;
}

uint32_t virtio_gpu_3d_cmd(paddr_t req_pa, uint32_t req_len, paddr_t resp_pa, uint32_t resp_len)
{
    return submit_sync_pa(req_pa, req_len, 0, 0, resp_pa, resp_len);
}

uint32_t virtio_gpu_3d_cmd2(paddr_t req1_pa, uint32_t req1_len, paddr_t req2_pa, uint32_t req2_len,
                            paddr_t resp_pa, uint32_t resp_len)
{
    return submit_sync_pa(req1_pa, req1_len, req2_pa, req2_len, resp_pa, resp_len);
}

int virtio_gpu_3d_async_acquire(void)
{
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    while (gpu3d_async_tail - gpu3d_async_head >= GPU_3D_ASYNC_SLOTS) {
        reap_locked(&wakes);
        if (gpu3d_async_tail - gpu3d_async_head < GPU_3D_ASYNC_SLOTS) {
            break;
        }
        if (any_wakes(&wakes)) {
            struct gpu_wakes pending = wakes;
            memset(&wakes, 0, sizeof(wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&gpu3d_async_slot_wait, &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    int slot = (int)(gpu3d_async_tail % GPU_3D_ASYNC_SLOTS);
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
    return slot;
}

void virtio_gpu_3d_async_submit(int slot, paddr_t req1_pa, uint32_t req1_len,
                                paddr_t req2_pa, uint32_t req2_len,
                                paddr_t resp_pa, uint32_t resp_len, uint64_t fence_id)
{
    spin_lock(&gpu_q_lock);
    gpu3d_async_slots[slot].fence_id = fence_id;
    gpu3d_async_slots[slot].submit_ns = monotonic_ns();
    gpu3d_async_slots[slot].done = false;
    gpu3d_async_tail++;
    uint16_t head = (uint16_t)(GPU_3D_ASYNC_DESC_BASE + (uint32_t)slot * GPU_3D_ASYNC_DESCS);
    chain3(head, req1_pa, req1_len, req2_pa, req2_len, resp_pa, resp_len);
    spin_unlock(&gpu_q_lock);
    virtio_mmio_notify(&gpu, 0);
}

static bool fence_pending_locked(uint64_t target)
{
    if (target == 0 || gpu3d_async_head == gpu3d_async_tail) {
        return false;
    }
    uint32_t oldest = gpu3d_async_head % GPU_3D_ASYNC_SLOTS;
    if ((int64_t)(gpu3d_async_slots[oldest].fence_id - target) > 0) {
        return false;
    }
    return (int64_t)(gpu3d_completed_fence - target) < 0;
}

void virtio_gpu_3d_wait_fence(uint64_t fence_id)
{
    if (fence_id == 0) {
        return;
    }
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    while (fence_pending_locked(fence_id)) {
        reap_locked(&wakes);
        if (!fence_pending_locked(fence_id)) {
            break;
        }
        if (any_wakes(&wakes)) {
            struct gpu_wakes pending = wakes;
            memset(&wakes, 0, sizeof(wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&gpu3d_fence_wait, &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    spin_unlock(&gpu_q_lock);
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
}

// A GPU compositor renders into a 3D resource and shows it directly, without copying it
// through the framebuffer; the framebuffer comes back when it stops (res_id 0)
int virtio_gpu_scanout_3d(uint32_t res_id, uint32_t w, uint32_t h)
{
    if (!gpu_ready || !gpu_has_virgl) {
        return -ENODEV;
    }
    mutex_lock(&gpu_mutex);
    wait_all_flushes();
    struct cmd_set_scanout s;
    hdr(&s, CMD_SET_SCANOUT);
    s.scanout_id = 0;
    if (res_id == 0) {
        spin_lock(&gpu_q_lock);
        uint32_t cw = fb_w;
        uint32_t ch = fb_h;
        uint32_t res = active_fb_res();
        spin_unlock(&gpu_q_lock);
        s.r = (struct gpu_rect){0, 0, cw, ch};
        s.resource_id = res;
    } else {
        s.r = (struct gpu_rect){0, 0, w, h};
        s.resource_id = res_id;
    }
    uint32_t r = command_sync(&s, sizeof(s), sizeof(struct gpu_hdr));
    if (r == RESP_OK_NODATA) {
        __atomic_store_n(&scanout_res, s.resource_id, __ATOMIC_RELEASE);
        if (res_id == 0) {
            uint32_t seq = 0;
            queue_flush_rect(0, 0, s.r.w, s.r.h, &seq); // what the framebuffer holds now
        }
    }
    mutex_unlock(&gpu_mutex);
    return r == RESP_OK_NODATA ? 0 : -EIO;
}

int virtio_gpu_flush_3d(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!gpu_ready || !gpu_has_virgl) {
        return -ENODEV;
    }
    mutex_lock(&gpu_mutex);
    if (__atomic_load_n(&scanout_res, __ATOMIC_ACQUIRE) != res_id) {
        mutex_unlock(&gpu_mutex);
        return -EINVAL;
    }
    struct cmd_flush f;
    hdr(&f, CMD_RESOURCE_FLUSH);
    f.r = (struct gpu_rect){x, y, w, h};
    f.resource_id = res_id;
    f.padding = 0;
    uint64_t t0 = monotonic_ns();
    uint32_t r = command_sync(&f, sizeof(f), sizeof(struct gpu_hdr));
    uint64_t t1 = monotonic_ns();
    if (r == RESP_OK_NODATA) {
        spin_lock(&gpu_q_lock);
        uint32_t seq = ++flush_seq;
        record_flush_time_locked(seq, w * h, t0, t1, VOSFB_FLUSH_TIME_3D);
        spin_unlock(&gpu_q_lock);
    }
    mutex_unlock(&gpu_mutex);
    return r == RESP_OK_NODATA ? 0 : -EIO;
}

uint32_t virtio_gpu_scanout_resource(void)
{
    return __atomic_load_n(&scanout_res, __ATOMIC_ACQUIRE);
}

bool virtio_gpu_present(void)
{
    return gpu_ready;
}

void virtio_gpu_set_node(struct vnode *vn)
{
    fb_node = vn;
    fb_idle_refs = __atomic_load_n(&vn->refcount, __ATOMIC_RELAXED);
}

void virtio_gpu_tick(void)
{
    if (!gpu_ready) {
        return;
    }
    uint64_t now = timer_ticks();
    uint64_t last = __atomic_load_n(&last_flush_tick, __ATOMIC_RELAXED);
    if (now - last < 3 || !__atomic_compare_exchange_n(&last_flush_tick, &last, now, false,
                                                       __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return;
    }
    if (!spin_trylock(&gpu_q_lock)) {
        return; // Queue lock is busy; try again on the next tick
    }
    struct gpu_wakes wakes = {0};
    reap_locked(&wakes);
    uint32_t events = virtio_cfg_read32(&gpu, CFG_EVENTS_READ);
    if (events) {
        virtio_cfg_write32(&gpu, CFG_EVENTS_CLEAR, events);
        if (events & EVENT_DISPLAY) {
            display_changed = true;
            wakes.display = true;
        }
    }
    bool in_use = fb_node && __atomic_load_n(&fb_node->refcount, __ATOMIC_RELAXED) > fb_idle_refs;
    if (!in_use) {
        explicit_flush = false;
    }
    bool need_notify = false;
    // A 3D resource on the screen (a GPU compositor) makes the framebuffer's frames pointless
    if ((fb_dirty || (in_use && !explicit_flush)) && !mode_changing &&
        flush_head == flush_tail &&
        (scanout_res == FB_RESOURCE || scanout_res == FB_RESOURCE_BACK)) {
        fb_dirty = false;
        need_notify = fill_and_push_flush_locked(0, 0, fb_w, fb_h, NULL);
    }
    spin_unlock(&gpu_q_lock);

    if (need_notify) {
        virtio_mmio_notify(&gpu, 0);
    }
    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
}

static int fb_get_page(struct vnode *vn, size_t index, paddr_t *out)
{
    (void)vn;
    spin_lock(&gpu_q_lock);
    if (index >= fb_back.nr_pages) {
        spin_unlock(&gpu_q_lock);
        return -ENXIO;
    }
    paddr_t pa = fb_back.contig ? fb_back.contig_pa + index * PAGE_SIZE : fb_back.pages[index];
    page_get(pa);
    spin_unlock(&gpu_q_lock);
    *out = pa;
    return 0;
}

static size_t fb_bytes_locked(void)
{
    return (size_t)fb_buf_stride * 2U;
}

static ssize_t fb_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn;
    (void)flags;
    mutex_lock(&gpu_mutex);
    size_t size = fb_bytes_locked();
    if (offset >= size) {
        mutex_unlock(&gpu_mutex);
        return 0;
    }
    len = len < size - offset ? len : size - offset;
    if (fb_back.contig) {
        memcpy(buf, (const uint8_t *)(uintptr_t)fb_back.contig_pa + offset, len);
    } else {
        uint8_t *dst = (uint8_t *)buf;
        size_t done = 0;
        while (done < len) {
            size_t pos = offset + done;
            size_t pg = pos / PAGE_SIZE;
            size_t off = pos % PAGE_SIZE;
            size_t chunk = PAGE_SIZE - off;
            if (chunk > len - done) {
                chunk = len - done;
            }
            memcpy(dst + done, (const uint8_t *)(uintptr_t)fb_back.pages[pg] + off, chunk);
            done += chunk;
        }
    }
    mutex_unlock(&gpu_mutex);
    return (ssize_t)len;
}

static ssize_t fb_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)flags;
    mutex_lock(&gpu_mutex);
    size_t size = fb_bytes_locked();
    if (offset >= size) {
        mutex_unlock(&gpu_mutex);
        return len ? -ENOSPC : 0;
    }
    len = len < size - offset ? len : size - offset;
    if (fb_back.contig) {
        memcpy((uint8_t *)(uintptr_t)fb_back.contig_pa + offset, buf, len);
    } else {
        const uint8_t *src = (const uint8_t *)buf;
        size_t done = 0;
        while (done < len) {
            size_t pos = offset + done;
            size_t pg = pos / PAGE_SIZE;
            size_t off = pos % PAGE_SIZE;
            size_t chunk = PAGE_SIZE - off;
            if (chunk > len - done) {
                chunk = len - done;
            }
            memcpy((uint8_t *)(uintptr_t)fb_back.pages[pg] + off, src + done, chunk);
            done += chunk;
        }
    }
    __atomic_store_n(&fb_dirty, true, __ATOMIC_RELEASE);
    mutex_unlock(&gpu_mutex);
    return (ssize_t)len;
}

static void fill_var(struct fb_var_screeninfo *v, uint32_t w, uint32_t h, uint32_t cur_buf)
{
    memset(v, 0, sizeof(*v));
    v->xres = v->xres_virtual = w;
    v->yres = h;
    v->yres_virtual = h * 2U;
    v->yoffset = cur_buf ? h : 0U;
    v->bits_per_pixel = 32;
    v->red = (struct fb_bitfield){16, 8, 0};
    v->green = (struct fb_bitfield){8, 8, 0};
    v->blue = (struct fb_bitfield){0, 8, 0};
    v->transp = (struct fb_bitfield){24, 0, 0}; // X8: no alpha channel
    v->height = v->width = 0xffffffffU; // Physical size unknown
    v->pixclock = 10000;
    v->vmode = 0; // FB_VMODE_NONINTERLACED
}

static bool mode_fits(uint32_t w, uint32_t h)
{
    return w > 0 && h > 0 && w <= FB_MAX_W && h <= FB_MAX_H;
}

static void cursor_send(uint32_t type, const struct vosfb_cursor_pos *pos, uint32_t resource,
                        uint32_t hot_x, uint32_t hot_y)
{
    struct gpu_wakes wakes = {0};
    spin_lock(&gpu_q_lock);
    while (cursor_inflight >= (int)cursorq.size) {
        reap_locked(&wakes);
        if (cursor_inflight < (int)cursorq.size) {
            break;
        }
        if (any_wakes(&wakes)) {
            struct gpu_wakes pending = wakes;
            memset(&wakes, 0, sizeof(wakes));
            spin_unlock(&gpu_q_lock);
            deliver_wakes(&pending);
            spin_lock(&gpu_q_lock);
            continue;
        }
        if (can_sleep_locked()) {
            proc_sleep(&cursor_wait, &gpu_q_lock, 0, false);
        } else {
            spin_unlock(&gpu_q_lock);
            __asm__ __volatile__("" ::: "memory");
            spin_lock(&gpu_q_lock);
        }
    }
    uint16_t d = cursor_next;
    cursor_next = (uint16_t)((cursor_next + 1) % cursorq.size);
    static struct cmd_cursor cmds[16] __attribute__((aligned(64)));
    struct cmd_cursor *cmd = &cmds[d % 16];
    hdr(cmd, type);
    cmd->scanout_id = 0;
    // The image's top left corner; negative near the top and left edges (the device reads it as
    // signed, as Linux sends it)
    cmd->x = (uint32_t)pos->x;
    cmd->y = (uint32_t)pos->y;
    cmd->padding = 0;
    cmd->resource_id = resource;
    cmd->hot_x = hot_x;
    cmd->hot_y = hot_y;
    cmd->padding2 = 0;
    cursorq.desc[d] = (struct vring_desc){(uint64_t)(uintptr_t)cmd, sizeof(*cmd), 0, 0};
    cursor_inflight++;
    virtq_push(&cursorq, d);
    spin_unlock(&gpu_q_lock);

    if (any_wakes(&wakes)) {
        deliver_wakes(&wakes);
    }
    virtio_mmio_notify(&gpu, 1);
}

static int fb_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    (void)vn;
    struct process *p = proc_current();
    switch (req) {
    case FBIOGET_VSCREENINFO: {
        spin_lock(&gpu_q_lock);
        uint32_t w = fb_w, h = fb_h, cur_buf = active_fb_buf;
        spin_unlock(&gpu_q_lock);
        struct fb_var_screeninfo v;
        fill_var(&v, w, h, cur_buf);
        return copy_to_user(p->root_pt, arg, &v, sizeof(v)) ? 0 : -EFAULT;
    }
    case FBIOPUT_VSCREENINFO: {
        struct fb_var_screeninfo v;
        if (!copy_from_user(p->root_pt, &v, arg, sizeof(v))) {
            return -EFAULT;
        }
        int err = 0;
        uint32_t cur_w, cur_h, cur_buf;
        spin_lock(&gpu_q_lock);
        cur_w = fb_w;
        cur_h = fb_h;
        cur_buf = active_fb_buf;
        spin_unlock(&gpu_q_lock);

        if ((v.xres != cur_w || v.yres != cur_h) && v.bits_per_pixel == 32) {
            if (!mode_fits(v.xres, v.yres)) {
                err = -EINVAL;
            } else {
                size_t new_stride = align_up((size_t)v.xres * v.yres * 4, PAGE_SIZE);
                size_t new_pages = (new_stride / PAGE_SIZE) * 2U;
                struct fb_backing new_b;
                // Allocate and zero outside both locks.
                if (!fb_alloc_backing(new_pages, &new_b)) {
                    err = -ENOMEM;
                } else {
                    mutex_lock(&gpu_mutex);
                    spin_lock(&gpu_q_lock);
                    mode_changing = true;
                    spin_unlock(&gpu_q_lock);

                    wait_all_flushes();
                    bool ok = set_mode_on_host(v.xres, v.yres, &new_b, true);

                    struct fb_backing old_b = {0};
                    spin_lock(&gpu_q_lock);
                    if (ok) {
                        old_b = fb_back;
                        fb_back = new_b;
                        fb_w = v.xres;
                        fb_h = v.yres;
                        fb_buf_stride = (uint32_t)new_stride;
                        cur_w = fb_w;
                        cur_h = fb_h;
                        cur_buf = active_fb_buf;
                    }
                    mode_changing = false;
                    spin_unlock(&gpu_q_lock);
                    mutex_unlock(&gpu_mutex);

                    if (ok) {
                        fb_free_backing(&old_b);
                    } else {
                        fb_free_backing(&new_b);
                        err = -EINVAL;
                    }
                }
            }
        }
        fill_var(&v, cur_w, cur_h, cur_buf); // Report the mode in effect, as fbdev drivers do
        return copy_to_user(p->root_pt, arg, &v, sizeof(v)) ? err : -EFAULT;
    }
    case FBIOGET_FSCREENINFO: {
        spin_lock(&gpu_q_lock);
        uint32_t w = fb_w, stride = fb_buf_stride;
        spin_unlock(&gpu_q_lock);
        struct fb_fix_screeninfo f;
        memset(&f, 0, sizeof(f));
        memcpy(f.id, "virtio-gpu", 11);
        f.smem_start = 0; // Not exposed: map /dev/fb0 instead
        f.smem_len = stride * 2U;
        f.type = 0;   // FB_TYPE_PACKED_PIXELS
        f.visual = 2; // FB_VISUAL_TRUECOLOR
        f.line_length = w * 4;
        return copy_to_user(p->root_pt, arg, &f, sizeof(f)) ? 0 : -EFAULT;
    }
    case FBIOPAN_DISPLAY:
    case FBIO_WAITFORVSYNC: {
        // Push the frame now and wait until the host has it, which is as close to a vertical
        // blank as this device gets.
        mutex_lock(&gpu_mutex);
        uint32_t seq = 0;
        bool queued = queue_flush_rect(0, 0, 0, 0, &seq);
        __atomic_store_n(&fb_dirty, false, __ATOMIC_RELEASE);
        mutex_unlock(&gpu_mutex);
        if (queued) {
            wait_flush_seq(seq);
        }
        return 0;
    }
    case FBIOBLANK:
        return 0;
    case VOSFB_CURSOR_IMAGE: {
        struct vosfb_cursor_image *img = (struct vosfb_cursor_image *)kmalloc(sizeof(*img));
        if (!img) {
            return -ENOMEM;
        }
        if (!copy_from_user(p->root_pt, img, arg, sizeof(*img))) {
            kfree(img);
            return -EFAULT;
        }
        mutex_lock(&gpu_mutex);
        memcpy((void *)(uintptr_t)cursor_mem, img->pixels, sizeof(img->pixels));
        spin_lock(&gpu_q_lock);
        cursor_hot_x = img->hot_x < CURSOR_SIZE ? img->hot_x : 0;
        cursor_hot_y = img->hot_y < CURSOR_SIZE ? img->hot_y : 0;
        cursor_stale = true;
        spin_unlock(&gpu_q_lock);
        struct cmd_transfer_2d t;
        hdr(&t, CMD_TRANSFER_TO_HOST_2D);
        t.r = (struct gpu_rect){0, 0, CURSOR_SIZE, CURSOR_SIZE};
        t.offset = 0;
        t.resource_id = CURSOR_RESOURCE;
        t.padding = 0;
        uint32_t resp = command_sync(&t, sizeof(t), sizeof(struct gpu_hdr));
        mutex_unlock(&gpu_mutex);
        kfree(img);
        return resp == RESP_OK_NODATA ? 0 : -EIO;
    }
    case VOSFB_CURSOR_MOVE: {
        struct vosfb_cursor_pos pos;
        if (!copy_from_user(p->root_pt, &pos, arg, sizeof(pos))) {
            return -EFAULT;
        }
        bool send = false;
        uint32_t type = 0, res = 0, hx = 0, hy = 0;
        spin_lock(&gpu_q_lock);
        bool show = pos.visible != 0;
        if (show != cursor_shown || show) {
            // UPDATE_CURSOR also moves it; it is needed to show, hide, or change the image.
            type = show && cursor_shown && !cursor_stale ? CMD_MOVE_CURSOR : CMD_UPDATE_CURSOR;
            res = show ? CURSOR_RESOURCE : 0;
            hx = cursor_hot_x;
            hy = cursor_hot_y;
            cursor_shown = show;
            if (show) {
                cursor_stale = false;
            }
            send = true;
        }
        spin_unlock(&gpu_q_lock);
        if (send) {
            cursor_send(type, &pos, res, hx, hy);
        }
        return 0;
    }
    case VOSFB_DISPLAY_SIZE: {
        mutex_lock(&gpu_mutex);
        bool changed = false;
        spin_lock(&gpu_q_lock);
        if (display_changed) {
            display_changed = false;
            changed = true;
        }
        spin_unlock(&gpu_q_lock);
        if (changed) {
            uint32_t w, h;
            if (query_display(&w, &h)) {
                w = w > FB_MAX_W ? FB_MAX_W : w;
                h = h > FB_MAX_H ? FB_MAX_H : h;
                spin_lock(&gpu_q_lock);
                want_w = w;
                want_h = h;
                spin_unlock(&gpu_q_lock);
            }
        }
        spin_lock(&gpu_q_lock);
        uint32_t size[2] = {want_w ? want_w : fb_w, want_h ? want_h : fb_h};
        spin_unlock(&gpu_q_lock);
        mutex_unlock(&gpu_mutex);
        return copy_to_user(p->root_pt, arg, size, sizeof(size)) ? 0 : -EFAULT;
    }
    case VOSFB_GET_MODES: {
        static const struct {
            uint32_t w, h;
        } std_modes[] = {
            {800, 600},   {1024, 768},  {1280, 720},  {1280, 800},
            {1440, 900},  {1600, 900},  {1680, 1050}, {1920, 1080},
            {1920, 1200}, {2560, 1440}, {2560, 1600}, {2880, 1800},
            {3840, 2160},
        };
        spin_lock(&gpu_q_lock);
        uint32_t cur_w = fb_w;
        uint32_t cur_h = fb_h;
        uint32_t pref_w = want_w ? want_w : fb_w;
        uint32_t pref_h = want_h ? want_h : fb_h;
        spin_unlock(&gpu_q_lock);

        struct vosfb_modes out;
        memset(&out, 0, sizeof(out));

        // Preferred mode always goes first.
        if (mode_fits(pref_w, pref_h)) {
            uint32_t flags = VOSFB_MODE_PREFERRED;
            if (pref_w == cur_w && pref_h == cur_h) {
                flags |= VOSFB_MODE_CURRENT;
            }
            out.modes[out.count++] = (struct vosfb_mode){pref_w, pref_h, flags};
        }

        // Collect remaining unique modes sorted ascending by (width, height).
        struct {
            uint32_t w, h;
        } extra[sizeof(std_modes) / sizeof(std_modes[0]) + 1];
        uint32_t nextra = 0;
        for (size_t i = 0; i < sizeof(std_modes) / sizeof(std_modes[0]); i++) {
            uint32_t w = std_modes[i].w;
            uint32_t h = std_modes[i].h;
            if (!mode_fits(w, h) || (w == pref_w && h == pref_h)) {
                continue;
            }
            extra[nextra].w = w;
            extra[nextra].h = h;
            nextra++;
        }
        bool have_cur = (cur_w == pref_w && cur_h == pref_h);
        for (uint32_t i = 0; i < nextra && !have_cur; i++) {
            if (extra[i].w == cur_w && extra[i].h == cur_h) {
                have_cur = true;
            }
        }
        if (!have_cur && mode_fits(cur_w, cur_h)) {
            uint32_t pos = nextra;
            while (pos > 0 && (extra[pos - 1].w > cur_w ||
                               (extra[pos - 1].w == cur_w && extra[pos - 1].h > cur_h))) {
                extra[pos] = extra[pos - 1];
                pos--;
            }
            extra[pos].w = cur_w;
            extra[pos].h = cur_h;
            nextra++;
        }
        for (uint32_t i = 0; i < nextra && out.count < VOSFB_MAX_MODES; i++) {
            uint32_t flags = (extra[i].w == cur_w && extra[i].h == cur_h) ? VOSFB_MODE_CURRENT : 0U;
            out.modes[out.count++] = (struct vosfb_mode){extra[i].w, extra[i].h, flags};
        }
        return copy_to_user(p->root_pt, arg, &out, sizeof(out)) ? 0 : -EFAULT;
    }
    case VOSFB_FLUSH: {
        struct vosfb_flush fl;
        if (!copy_from_user(p->root_pt, &fl, arg, sizeof(fl))) {
            return -EFAULT;
        }
        mutex_lock(&gpu_mutex);
        spin_lock(&gpu_q_lock);
        explicit_flush = true;
        spin_unlock(&gpu_q_lock);
        __atomic_store_n(&fb_dirty, false, __ATOMIC_RELEASE);
        bool queued = queue_flush_rect(fl.x, fl.y, fl.w, fl.h, &fl.seq);
        mutex_unlock(&gpu_mutex);

        if (!(fl.flags & VOSFB_FLUSH_ASYNC)) {
            if (queued) {
                wait_flush_seq(fl.seq);
            }
        } else {
            struct gpu_wakes wakes = {0};
            spin_lock(&gpu_q_lock);
            reap_locked(&wakes);
            spin_unlock(&gpu_q_lock);
            if (any_wakes(&wakes)) {
                deliver_wakes(&wakes);
            }
        }
        fl.completed_seq = __atomic_load_n(&flush_completed_seq, __ATOMIC_ACQUIRE);
        return copy_to_user(p->root_pt, arg, &fl, sizeof(fl)) ? 0 : -EFAULT;
    }
    case VOSFB_FLUSH_TIMES: {
        mutex_lock(&gpu_mutex);
        spin_lock(&gpu_q_lock);
        uint32_t cnt = flush_time_count;
        ioctl_ft_buf.count = cnt;
        ioctl_ft_buf.dropped = flush_time_dropped;
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t idx = (flush_time_head + i) % VOSFB_MAX_FLUSH_TIMES;
            ioctl_ft_buf.entries[i] = flush_time_ring[idx];
        }
        flush_time_head = 0U;
        flush_time_count = 0U;
        flush_time_dropped = 0U;
        spin_unlock(&gpu_q_lock);
        bool ok = copy_to_user(p->root_pt, arg, &ioctl_ft_buf, sizeof(ioctl_ft_buf));
        mutex_unlock(&gpu_mutex);
        return ok ? 0 : -EFAULT;
    }
    case VOSFB_FLIP: {
        struct vosfb_flip fl;
        if (!copy_from_user(p->root_pt, &fl, arg, sizeof(fl))) {
            return -EFAULT;
        }
        if (fl.flags & VOSFB_FLIP_QUERY) {
            spin_lock(&gpu_q_lock);
            fl.buffer = active_fb_buf;
            fl.buf_stride = fb_buf_stride;
            spin_unlock(&gpu_q_lock);
            fl.seq = 0U;
            fl.completed_seq = __atomic_load_n(&flush_completed_seq, __ATOMIC_ACQUIRE);
            return copy_to_user(p->root_pt, arg, &fl, sizeof(fl)) ? 0 : -EFAULT;
        }
        if (fl.buffer > 1U) {
            return -EINVAL;
        }
        mutex_lock(&gpu_mutex);
        spin_lock(&gpu_q_lock);
        explicit_flush = true;
        uint32_t cur_buf = active_fb_buf;
        uint32_t w = fb_w, h = fb_h, stride = fb_buf_stride;
        bool full = fb_buf_dirty_full[fl.buffer] || fl.w == 0U || fl.h == 0U;
        spin_unlock(&gpu_q_lock);
        __atomic_store_n(&fb_dirty, false, __ATOMIC_RELEASE);

        if (fl.buffer == cur_buf) {
            bool queued = queue_flush_rect(fl.x, fl.y, fl.w, fl.h, &fl.seq);
            mutex_unlock(&gpu_mutex);
            if (!(fl.flags & VOSFB_FLIP_ASYNC) && queued) {
                wait_flush_seq(fl.seq);
            }
            fl.buffer = cur_buf;
            fl.buf_stride = stride;
            fl.completed_seq = __atomic_load_n(&flush_completed_seq, __ATOMIC_ACQUIRE);
            return copy_to_user(p->root_pt, arg, &fl, sizeof(fl)) ? 0 : -EFAULT;
        }

        // Cross-buffer page flip: drain prior async flushes so ordering is exact.
        wait_all_flushes();
        uint32_t target = fl.buffer;
        uint32_t target_res = target ? FB_RESOURCE_BACK : FB_RESOURCE;
        uint32_t rx = full ? 0U : fl.x;
        uint32_t ry = full ? 0U : fl.y;
        uint32_t rw = full ? w : fl.w;
        uint32_t rh = full ? h : fl.h;
        if (rx >= w) { rx = 0U; rw = w; }
        if (ry >= h) { ry = 0U; rh = h; }
        if (rx + rw > w) { rw = w - rx; }
        if (ry + rh > h) { rh = h - ry; }

        uint64_t t0 = monotonic_ns();
        struct cmd_transfer_2d tr;
        hdr(&tr, CMD_TRANSFER_TO_HOST_2D);
        tr.r = (struct gpu_rect){rx, ry, rw, rh};
        tr.offset = ((uint64_t)ry * w + rx) * 4ULL;
        tr.resource_id = target_res;
        tr.padding = 0;
        uint32_t r1 = command_sync(&tr, sizeof(tr), sizeof(struct gpu_hdr));

        struct cmd_set_scanout ss;
        hdr(&ss, CMD_SET_SCANOUT);
        ss.r = (struct gpu_rect){0, 0, w, h};
        ss.scanout_id = 0;
        ss.resource_id = target_res;
        uint32_t r2 = (r1 == RESP_OK_NODATA) ? command_sync(&ss, sizeof(ss), sizeof(struct gpu_hdr)) : r1;

        struct cmd_flush cf;
        hdr(&cf, CMD_RESOURCE_FLUSH);
        cf.r = (struct gpu_rect){rx, ry, rw, rh};
        cf.resource_id = target_res;
        cf.padding = 0;
        uint32_t r3 = (r2 == RESP_OK_NODATA) ? command_sync(&cf, sizeof(cf), sizeof(struct gpu_hdr)) : r2;
        uint64_t t1 = monotonic_ns();

        if (r3 != RESP_OK_NODATA) {
            mutex_unlock(&gpu_mutex);
            return -EIO;
        }

        spin_lock(&gpu_q_lock);
        active_fb_buf = target;
        fb_buf_dirty_full[target] = false;
        uint32_t seq = ++flush_seq;
        record_flush_time_locked(seq, rw * rh, t0, t1, 0U);
        __atomic_store_n(&flush_completed_seq, seq, __ATOMIC_RELEASE);
        spin_unlock(&gpu_q_lock);
        __atomic_store_n(&scanout_res, target_res, __ATOMIC_RELEASE);
        mutex_unlock(&gpu_mutex);

        fl.buffer = target;
        fl.seq = seq;
        fl.completed_seq = seq;
        fl.buf_stride = stride;
        return copy_to_user(p->root_pt, arg, &fl, sizeof(fl)) ? 0 : -EFAULT;
    }
    default:
        return -ENOTTY;
    }
}

// POLLPRI: the host display asked for another size (VOSFB_DISPLAY_SIZE tells which).
static short fb_poll(struct vnode *vn, int flags, short events)
{
    (void)vn;
    (void)flags;
    poll_register(&display_changed);
    short revents = (short)(events & (POLLIN | POLLOUT));
    if (__atomic_load_n(&display_changed, __ATOMIC_RELAXED)) {
        revents |= (short)(events & POLLPRI);
    }
    return revents;
}

static const struct vnode_ops fb_ops = {
    .read = fb_read,
    .write = fb_write,
    .ioctl = fb_ioctl,
    .poll = fb_poll,
    .get_page = fb_get_page,
};

const struct vnode_ops *virtio_gpu_fb_ops(void)
{
    return &fb_ops;
}
