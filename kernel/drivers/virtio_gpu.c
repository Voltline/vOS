// FILE: kernel/drivers/virtio_gpu.c
// VirtIO-GPU in 2D mode behind /dev/fb0 (Linux fbdev). The framebuffer is guest memory that
// backs a host resource; programs map it and draw, and the driver copies it to the display
// (TRANSFER_TO_HOST_2D, then RESOURCE_FLUSH) about 30 times a second while /dev/fb0 is in use,
// and at once on FBIOPAN_DISPLAY. A 64x64 hardware cursor goes over the cursor queue.

#include "virtio_mmio.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "trap.h"
#include "vfs.h"

#define CMD_GET_DISPLAY_INFO     0x0100U
#define CMD_RESOURCE_CREATE_2D   0x0101U
#define CMD_RESOURCE_UNREF       0x0102U
#define CMD_SET_SCANOUT          0x0103U
#define CMD_RESOURCE_FLUSH       0x0104U
#define CMD_TRANSFER_TO_HOST_2D  0x0105U
#define CMD_RESOURCE_ATTACH_BACKING 0x0106U
#define CMD_UPDATE_CURSOR        0x0300U
#define CMD_MOVE_CURSOR          0x0301U
#define RESP_OK_NODATA           0x1100U
#define RESP_OK_DISPLAY_INFO     0x1101U

#define FORMAT_B8G8R8A8 1U // Bytes B, G, R, A: 0xAARRGGBB as a little-endian word
#define FORMAT_B8G8R8X8 2U

#define EVENT_DISPLAY 1U
#define CFG_EVENTS_READ  0
#define CFG_EVENTS_CLEAR 4
#define CFG_NUM_CAPSETS  12
#define VIRTIO_GPU_F_VIRGL (1U << 0)

#define FB_RESOURCE     1U
#define CURSOR_RESOURCE 2U
#define CURSOR_SIZE     64U

// The framebuffer is sized for the largest mode the display may switch to: room for a HiDPI
// desktop at twice the points of a large Retina window (37 MiB).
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

struct vosfb_flush {
    uint32_t x, y, w, h;
    uint32_t flags;
    uint32_t seq;
    uint32_t completed_seq;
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

// Control queue descriptors: 0-1 a synchronous command, 2-5 the periodic transfer and flush,
// 6-8 a 3-descriptor synchronous 3D command chain (header + payload + response).
#define CTRL_SYNC  0
#define CTRL_XFER  2
#define CTRL_FLUSH 4
#define CTRL_3D    6

static struct virtio_dev gpu;
static struct virtq ctrlq;
static struct virtq cursorq;
static bool gpu_ready;
static bool gpu_has_virgl;
static struct spinlock gpu_lock = SPINLOCK_INIT("virtio_gpu");

static paddr_t fb_mem;
static size_t fb_pages;
static uint32_t fb_w, fb_h;
static paddr_t cursor_mem;

static uint32_t scanout_res = 1;  // what scanout 0 shows: FB_RESOURCE, or a 3D resource of /dev/vosgpu
static bool sync_done;
static int flush_inflight;
static uint32_t flush_seq;
static uint32_t flush_completed_seq;
static bool explicit_flush;    // Caller drives flushes via VOSFB_FLUSH; skip 30 Hz full-screen tick
static uint16_t cursor_next;   // Next cursor queue descriptor
static int cursor_inflight;
static bool display_changed;   // The host asked for another size
static uint32_t want_w, want_h;
static uint64_t last_flush_tick;
static bool fb_dirty;          // Written by write(); push it even if nobody keeps it open
static struct vnode *fb_node;
static int fb_idle_refs;       // References that devfs itself holds

// Requests and responses live in one page, separate for each descriptor slot.
static uint8_t *cmd_page;
#define SLOT(i) (cmd_page + (i) * 256)

static struct gpu_hdr *sync_resp(void)
{
    return (struct gpu_hdr *)SLOT(1);
}

static void reap_locked(void)
{
    uint32_t id;
    while (virtq_pop(&ctrlq, &id, NULL)) {
        if (id == CTRL_SYNC || id == CTRL_3D) {
            sync_done = true;
        } else {
            flush_inflight--;
            if (id == CTRL_FLUSH) {
                flush_completed_seq = flush_seq;
                proc_wakeup_io(&flush_completed_seq);
            }
        }
    }
    while (virtq_pop(&cursorq, &id, NULL)) {
        cursor_inflight--;
    }
}

static void chain(uint16_t head, void *req, uint32_t req_len, void *resp, uint32_t resp_len)
{
    ctrlq.desc[head] = (struct vring_desc){(uint64_t)(uintptr_t)req, req_len, VRING_DESC_F_NEXT,
                                           (uint16_t)(head + 1)};
    ctrlq.desc[head + 1] = (struct vring_desc){(uint64_t)(uintptr_t)resp, resp_len, VRING_DESC_F_WRITE, 0};
    virtq_push(&ctrlq, head);
}

// Run one command and wait for its response; the lock is held.
static uint32_t command_locked(const void *req, uint32_t req_len, uint32_t resp_len)
{
    memcpy(SLOT(0), req, req_len);
    memset(SLOT(1), 0, resp_len);
    sync_done = false;
    chain(CTRL_SYNC, SLOT(0), req_len, SLOT(1), resp_len);
    virtio_mmio_notify(&gpu, 0);
    while (!sync_done) {
        reap_locked();
    }
    return sync_resp()->type;
}

static void hdr(void *cmd, uint32_t type)
{
    struct gpu_hdr *h = (struct gpu_hdr *)cmd;
    memset(h, 0, sizeof(*h));
    h->type = type;
}

// Queue a transfer of a clipped rectangle and a flush, without waiting.
static uint32_t push_rect_locked(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (w == 0 || h == 0) {
        x = 0;
        y = 0;
        w = fb_w;
        h = fb_h;
    } else {
        if (x >= fb_w || y >= fb_h) {
            return flush_seq;
        }
        if (w > fb_w - x) {
            w = fb_w - x;
        }
        if (h > fb_h - y) {
            h = fb_h - y;
        }
    }
    struct cmd_transfer_2d *t = (struct cmd_transfer_2d *)SLOT(CTRL_XFER);
    hdr(t, CMD_TRANSFER_TO_HOST_2D);
    t->r = (struct gpu_rect){x, y, w, h};
    t->offset = ((uint64_t)y * fb_w + x) * 4ULL;
    t->resource_id = FB_RESOURCE;
    t->padding = 0;
    struct cmd_flush *f = (struct cmd_flush *)SLOT(CTRL_FLUSH);
    hdr(f, CMD_RESOURCE_FLUSH);
    f->r = (struct gpu_rect){x, y, w, h};
    f->resource_id = FB_RESOURCE;
    f->padding = 0;
    flush_seq++;
    flush_inflight += 2;
    chain(CTRL_XFER, t, sizeof(*t), SLOT(CTRL_XFER + 1), sizeof(struct gpu_hdr));
    chain(CTRL_FLUSH, f, sizeof(*f), SLOT(CTRL_FLUSH + 1), sizeof(struct gpu_hdr));
    virtio_mmio_notify(&gpu, 0);
    return flush_seq;
}

// Queue a transfer of the whole framebuffer and a flush, without waiting.
static void push_frame_locked(void)
{
    (void)push_rect_locked(0, 0, fb_w, fb_h);
}

static void wait_frames_locked(void)
{
    while (flush_inflight > 0) {
        reap_locked();
    }
}

static bool query_display_locked(uint32_t *w, uint32_t *h)
{
    struct gpu_hdr req;
    hdr(&req, CMD_GET_DISPLAY_INFO);
    if (command_locked(&req, sizeof(req), sizeof(struct resp_display_info)) != RESP_OK_DISPLAY_INFO) {
        return false;
    }
    struct resp_display_info *info = (struct resp_display_info *)SLOT(1);
    if (!info->pmodes[0].enabled || info->pmodes[0].r.w == 0 || info->pmodes[0].r.h == 0) {
        return false;
    }
    *w = info->pmodes[0].r.w;
    *h = info->pmodes[0].r.h;
    return true;
}

// Create the framebuffer resource at `w` x `h` over the preallocated pages and show it.
static bool set_mode_locked(uint32_t w, uint32_t h, bool replace)
{
    if (replace) {
        struct cmd_set_scanout off;
        hdr(&off, CMD_SET_SCANOUT);
        off.r = (struct gpu_rect){0, 0, 0, 0};
        off.scanout_id = 0;
        off.resource_id = 0;
        command_locked(&off, sizeof(off), sizeof(struct gpu_hdr));
        struct cmd_unref u;
        hdr(&u, CMD_RESOURCE_UNREF);
        u.resource_id = FB_RESOURCE;
        u.padding = 0;
        command_locked(&u, sizeof(u), sizeof(struct gpu_hdr));
    }
    struct cmd_create_2d c;
    hdr(&c, CMD_RESOURCE_CREATE_2D);
    c.resource_id = FB_RESOURCE;
    c.format = FORMAT_B8G8R8X8;
    c.width = w;
    c.height = h;
    if (command_locked(&c, sizeof(c), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    struct cmd_attach_backing a;
    hdr(&a, CMD_RESOURCE_ATTACH_BACKING);
    a.resource_id = FB_RESOURCE;
    a.nr_entries = 1;
    a.addr = fb_mem;
    a.length = w * h * 4;
    a.padding = 0;
    if (command_locked(&a, sizeof(a), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    struct cmd_set_scanout s;
    hdr(&s, CMD_SET_SCANOUT);
    s.r = (struct gpu_rect){0, 0, w, h};
    s.scanout_id = 0;
    s.resource_id = FB_RESOURCE;
    if (command_locked(&s, sizeof(s), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    scanout_res = FB_RESOURCE;
    fb_w = w;
    fb_h = h;
    return true;
}

static bool cursor_init_locked(void)
{
    cursor_mem = alloc_pages(CURSOR_SIZE * CURSOR_SIZE * 4 / PAGE_SIZE);
    struct cmd_create_2d c;
    hdr(&c, CMD_RESOURCE_CREATE_2D);
    c.resource_id = CURSOR_RESOURCE;
    c.format = FORMAT_B8G8R8A8;
    c.width = CURSOR_SIZE;
    c.height = CURSOR_SIZE;
    if (command_locked(&c, sizeof(c), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
        return false;
    }
    struct cmd_attach_backing a;
    hdr(&a, CMD_RESOURCE_ATTACH_BACKING);
    a.resource_id = CURSOR_RESOURCE;
    a.nr_entries = 1;
    a.addr = cursor_mem;
    a.length = CURSOR_SIZE * CURSOR_SIZE * 4;
    a.padding = 0;
    return command_locked(&a, sizeof(a), sizeof(struct gpu_hdr)) == RESP_OK_NODATA;
}

void virtio_gpu_init(void)
{
    int slot = 0;
    if (!virtio_mmio_find(VIRTIO_DEV_GPU, &slot, &gpu) || !virtio_mmio_begin(&gpu, VIRTIO_GPU_F_VIRGL) ||
        !virtio_mmio_queue(&gpu, 0, 64, &ctrlq) || !virtio_mmio_queue(&gpu, 1, 16, &cursorq)) {
        return;
    }
    gpu_has_virgl = (virtio_mmio_device_features(&gpu) & VIRTIO_GPU_F_VIRGL) != 0;
    // The device needs no interrupts: completions are reaped from the timer tick.
    ctrlq.avail[0] = 1; // VRING_AVAIL_F_NO_INTERRUPT
    cursorq.avail[0] = 1;
    virtio_mmio_ready(&gpu);
    cmd_page = (uint8_t *)(uintptr_t)alloc_page();

    spin_lock(&gpu_lock);
    uint32_t w = 1280;
    uint32_t h = 800;
    query_display_locked(&w, &h);
    w = w > FB_MAX_W ? FB_MAX_W : w;
    h = h > FB_MAX_H ? FB_MAX_H : h;
    fb_pages = align_up((size_t)FB_MAX_W * FB_MAX_H * 4, PAGE_SIZE) / PAGE_SIZE;
    fb_mem = alloc_pages_aligned_try(fb_pages, HUGE_PAGE_SIZE);
    if (!fb_mem) {
        fb_mem = alloc_pages_try(fb_pages);
    }
    bool ok = fb_mem && set_mode_locked(w, h, false) && cursor_init_locked();
    if (ok) {
        push_frame_locked(); // Show a black screen instead of QEMU's "not initialized" text
        wait_frames_locked();
    }
    spin_unlock(&gpu_lock);
    if (!ok) {
        printf("[INIT] VirtIO-GPU: setup failed\n");
        return;
    }
    gpu_ready = true;
    printf("[INIT] VirtIO-GPU ready: %ux%u framebuffer on /dev/fb0\n", fb_w, fb_h);
    if (gpu_has_virgl) {
        virtio_gpu_3d_init();
    }
}

bool virtio_gpu_has_3d(void)
{
    return gpu_ready && gpu_has_virgl;
}

uint32_t virtio_gpu_num_capsets(void)
{
    return gpu_has_virgl ? virtio_cfg_read32(&gpu, CFG_NUM_CAPSETS) : 0;
}

uint32_t virtio_gpu_3d_cmd(paddr_t req_pa, uint32_t req_len, paddr_t resp_pa, uint32_t resp_len)
{
    spin_lock(&gpu_lock);
    sync_done = false;
    ctrlq.desc[CTRL_3D] = (struct vring_desc){(uint64_t)req_pa, req_len, VRING_DESC_F_NEXT, CTRL_3D + 1};
    ctrlq.desc[CTRL_3D + 1] = (struct vring_desc){(uint64_t)resp_pa, resp_len, VRING_DESC_F_WRITE, 0};
    virtq_push(&ctrlq, CTRL_3D);
    virtio_mmio_notify(&gpu, 0);
    while (!sync_done) {
        reap_locked();
    }
    uint32_t type = ((const struct gpu_hdr *)(uintptr_t)resp_pa)->type;
    spin_unlock(&gpu_lock);
    return type;
}

uint32_t virtio_gpu_3d_cmd2(paddr_t req1_pa, uint32_t req1_len, paddr_t req2_pa, uint32_t req2_len,
                            paddr_t resp_pa, uint32_t resp_len)
{
    spin_lock(&gpu_lock);
    sync_done = false;
    ctrlq.desc[CTRL_3D] = (struct vring_desc){(uint64_t)req1_pa, req1_len, VRING_DESC_F_NEXT, CTRL_3D + 1};
    ctrlq.desc[CTRL_3D + 1] = (struct vring_desc){(uint64_t)req2_pa, req2_len, VRING_DESC_F_NEXT, CTRL_3D + 2};
    ctrlq.desc[CTRL_3D + 2] = (struct vring_desc){(uint64_t)resp_pa, resp_len, VRING_DESC_F_WRITE, 0};
    virtq_push(&ctrlq, CTRL_3D);
    virtio_mmio_notify(&gpu, 0);
    while (!sync_done) {
        reap_locked();
    }
    uint32_t type = ((const struct gpu_hdr *)(uintptr_t)resp_pa)->type;
    spin_unlock(&gpu_lock);
    return type;
}

// A GPU compositor renders into a 3D resource and shows it directly, without copying it
// through the framebuffer; the framebuffer comes back when it stops (res_id 0)
int virtio_gpu_scanout_3d(uint32_t res_id, uint32_t w, uint32_t h)
{
    if (!gpu_ready || !gpu_has_virgl) {
        return -ENODEV;
    }
    spin_lock(&gpu_lock);
    wait_frames_locked();
    struct cmd_set_scanout s;
    hdr(&s, CMD_SET_SCANOUT);
    s.scanout_id = 0;
    if (res_id == 0) {
        s.r = (struct gpu_rect){0, 0, fb_w, fb_h};
        s.resource_id = FB_RESOURCE;
    } else {
        s.r = (struct gpu_rect){0, 0, w, h};
        s.resource_id = res_id;
    }
    uint32_t r = command_locked(&s, sizeof(s), sizeof(struct gpu_hdr));
    if (r == RESP_OK_NODATA) {
        scanout_res = s.resource_id;
        if (res_id == 0) {
            push_frame_locked();    // what the framebuffer holds now
        }
    }
    spin_unlock(&gpu_lock);
    return r == RESP_OK_NODATA ? 0 : -EIO;
}

int virtio_gpu_flush_3d(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!gpu_ready || !gpu_has_virgl) {
        return -ENODEV;
    }
    spin_lock(&gpu_lock);
    if (scanout_res != res_id) {
        spin_unlock(&gpu_lock);
        return -EINVAL;
    }
    struct cmd_flush f;
    hdr(&f, CMD_RESOURCE_FLUSH);
    f.r = (struct gpu_rect){x, y, w, h};
    f.resource_id = res_id;
    f.padding = 0;
    uint32_t r = command_locked(&f, sizeof(f), sizeof(struct gpu_hdr));
    spin_unlock(&gpu_lock);
    return r == RESP_OK_NODATA ? 0 : -EIO;
}

uint32_t virtio_gpu_scanout_resource(void)
{
    return __atomic_load_n(&scanout_res, __ATOMIC_RELAXED);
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
    if (!spin_trylock(&gpu_lock)) {
        return; // A system call is talking to the device; try again on the next tick
    }
    reap_locked();
    uint32_t events = virtio_cfg_read32(&gpu, CFG_EVENTS_READ);
    if (events) {
        virtio_cfg_write32(&gpu, CFG_EVENTS_CLEAR, events);
        if (events & EVENT_DISPLAY) {
            display_changed = true;
            proc_wakeup_io(&display_changed);
        }
    }
    bool in_use = fb_node && __atomic_load_n(&fb_node->refcount, __ATOMIC_RELAXED) > fb_idle_refs;
    if (!in_use) {
        explicit_flush = false;
    }
    // A 3D resource on the screen (a GPU compositor) makes the framebuffer's frames pointless
    if ((fb_dirty || (in_use && !explicit_flush)) && flush_inflight == 0 && scanout_res == FB_RESOURCE) {
        fb_dirty = false;
        push_frame_locked();
    }
    spin_unlock(&gpu_lock);
}

// Apply a size change the host asked for; the lock is held.
static void refresh_display_locked(void)
{
    if (!display_changed) {
        return;
    }
    display_changed = false;
    uint32_t w, h;
    if (query_display_locked(&w, &h)) {
        want_w = w;
        want_h = h;
    }
}

static int fb_get_page(struct vnode *vn, size_t index, paddr_t *out)
{
    (void)vn;
    if (index >= fb_pages) {
        return -ENXIO;
    }
    *out = fb_mem + index * PAGE_SIZE;
    page_get(*out);
    return 0;
}

static size_t fb_bytes(void)
{
    return (size_t)fb_w * fb_h * 4;
}

static ssize_t fb_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn;
    (void)flags;
    size_t size = fb_bytes();
    if (offset >= size) {
        return 0;
    }
    len = len < size - offset ? len : size - offset;
    memcpy(buf, (const uint8_t *)(uintptr_t)fb_mem + offset, len);
    return (ssize_t)len;
}

static ssize_t fb_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)flags;
    size_t size = fb_bytes();
    if (offset >= size) {
        return len ? -ENOSPC : 0;
    }
    len = len < size - offset ? len : size - offset;
    memcpy((uint8_t *)(uintptr_t)fb_mem + offset, buf, len);
    fb_dirty = true;
    return (ssize_t)len;
}

static void fill_var(struct fb_var_screeninfo *v)
{
    memset(v, 0, sizeof(*v));
    v->xres = v->xres_virtual = fb_w;
    v->yres = v->yres_virtual = fb_h;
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

static void cursor_send_locked(uint32_t type, const struct vosfb_cursor_pos *pos, uint32_t resource,
                               uint32_t hot_x, uint32_t hot_y)
{
    while (cursor_inflight >= (int)cursorq.size) {
        reap_locked();
    }
    uint16_t d = cursor_next;
    cursor_next = (uint16_t)((cursor_next + 1) % cursorq.size);
    static struct cmd_cursor cmds[16] __attribute__((aligned(64)));
    struct cmd_cursor *cmd = &cmds[d % 16];
    hdr(cmd, type);
    cmd->scanout_id = 0;
    cmd->x = pos->x < 0 ? 0 : (uint32_t)pos->x;
    cmd->y = pos->y < 0 ? 0 : (uint32_t)pos->y;
    cmd->padding = 0;
    cmd->resource_id = resource;
    cmd->hot_x = hot_x;
    cmd->hot_y = hot_y;
    cmd->padding2 = 0;
    cursorq.desc[d] = (struct vring_desc){(uint64_t)(uintptr_t)cmd, sizeof(*cmd), 0, 0};
    cursor_inflight++;
    virtq_push(&cursorq, d);
    virtio_mmio_notify(&gpu, 1);
}

static uint32_t cursor_hot_x, cursor_hot_y;
static bool cursor_shown;
static bool cursor_stale; // a new image since the cursor was last shown: MOVE_CURSOR would keep the old one

static int fb_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    (void)vn;
    struct process *p = proc_current();
    switch (req) {
    case FBIOGET_VSCREENINFO: {
        struct fb_var_screeninfo v;
        fill_var(&v);
        return copy_to_user(p->root_pt, arg, &v, sizeof(v)) ? 0 : -EFAULT;
    }
    case FBIOPUT_VSCREENINFO: {
        struct fb_var_screeninfo v;
        if (!copy_from_user(p->root_pt, &v, arg, sizeof(v))) {
            return -EFAULT;
        }
        int err = 0;
        if ((v.xres != fb_w || v.yres != fb_h) && v.bits_per_pixel == 32) {
            if (!mode_fits(v.xres, v.yres)) {
                err = -EINVAL;
            } else {
                spin_lock(&gpu_lock);
                wait_frames_locked();
                memset((void *)(uintptr_t)fb_mem, 0, fb_pages * PAGE_SIZE);
                err = set_mode_locked(v.xres, v.yres, true) ? 0 : -EINVAL;
                spin_unlock(&gpu_lock);
            }
        }
        fill_var(&v); // Report the mode in effect, as fbdev drivers do
        return copy_to_user(p->root_pt, arg, &v, sizeof(v)) ? err : -EFAULT;
    }
    case FBIOGET_FSCREENINFO: {
        struct fb_fix_screeninfo f;
        memset(&f, 0, sizeof(f));
        memcpy(f.id, "virtio-gpu", 11);
        f.smem_start = 0; // Not exposed: map /dev/fb0 instead
        f.smem_len = (uint32_t)fb_bytes();
        f.type = 0;   // FB_TYPE_PACKED_PIXELS
        f.visual = 2; // FB_VISUAL_TRUECOLOR
        f.line_length = fb_w * 4;
        return copy_to_user(p->root_pt, arg, &f, sizeof(f)) ? 0 : -EFAULT;
    }
    case FBIOPAN_DISPLAY:
    case FBIO_WAITFORVSYNC:
        // Push the frame now and wait until the host has it, which is as close to a vertical
        // blank as this device gets.
        spin_lock(&gpu_lock);
        wait_frames_locked();
        push_frame_locked();
        wait_frames_locked();
        fb_dirty = false;
        spin_unlock(&gpu_lock);
        return 0;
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
        spin_lock(&gpu_lock);
        memcpy((void *)(uintptr_t)cursor_mem, img->pixels, sizeof(img->pixels));
        cursor_hot_x = img->hot_x < CURSOR_SIZE ? img->hot_x : 0;
        cursor_hot_y = img->hot_y < CURSOR_SIZE ? img->hot_y : 0;
        cursor_stale = true;
        struct cmd_transfer_2d t;
        hdr(&t, CMD_TRANSFER_TO_HOST_2D);
        t.r = (struct gpu_rect){0, 0, CURSOR_SIZE, CURSOR_SIZE};
        t.offset = 0;
        t.resource_id = CURSOR_RESOURCE;
        t.padding = 0;
        uint32_t resp = command_locked(&t, sizeof(t), sizeof(struct gpu_hdr));
        spin_unlock(&gpu_lock);
        kfree(img);
        return resp == RESP_OK_NODATA ? 0 : -EIO;
    }
    case VOSFB_CURSOR_MOVE: {
        struct vosfb_cursor_pos pos;
        if (!copy_from_user(p->root_pt, &pos, arg, sizeof(pos))) {
            return -EFAULT;
        }
        spin_lock(&gpu_lock);
        bool show = pos.visible != 0;
        if (show != cursor_shown || show) {
            // UPDATE_CURSOR also moves it; it is needed to show, hide, or change the image.
            uint32_t type = show && cursor_shown && !cursor_stale ? CMD_MOVE_CURSOR : CMD_UPDATE_CURSOR;
            cursor_send_locked(type, &pos, show ? CURSOR_RESOURCE : 0, cursor_hot_x, cursor_hot_y);
            cursor_shown = show;
            if (show) {
                cursor_stale = false;
            }
        }
        spin_unlock(&gpu_lock);
        return 0;
    }
    case VOSFB_DISPLAY_SIZE: {
        spin_lock(&gpu_lock);
        refresh_display_locked();
        uint32_t size[2] = {want_w ? want_w : fb_w, want_h ? want_h : fb_h};
        spin_unlock(&gpu_lock);
        return copy_to_user(p->root_pt, arg, size, sizeof(size)) ? 0 : -EFAULT;
    }
    case VOSFB_FLUSH: {
        struct vosfb_flush fl;
        if (!copy_from_user(p->root_pt, &fl, arg, sizeof(fl))) {
            return -EFAULT;
        }
        spin_lock(&gpu_lock);
        explicit_flush = true;
        reap_locked();
        wait_frames_locked();
        fl.seq = push_rect_locked(fl.x, fl.y, fl.w, fl.h);
        if (!(fl.flags & VOSFB_FLUSH_ASYNC)) {
            wait_frames_locked();
        } else {
            reap_locked();
        }
        fl.completed_seq = flush_completed_seq;
        fb_dirty = false;
        spin_unlock(&gpu_lock);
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
