// FILE: kernel/drivers/virtio_gpu_3d.c
// VirtIO-GPU 3D (Virgl) backend exposed via /dev/vosgpu.
// Each open() gets its own host 3D context (ctx_id) and resource table; close() detaches,
// unrefs, and frees all remaining resources and destroys the context automatically.

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "vfs.h"
#include "virtio_mmio.h"

#define VOSGPU_GET_CAPS           0x5620UL
#define VOSGPU_RES_CREATE         0x5621UL
#define VOSGPU_RES_DESTROY        0x5622UL
#define VOSGPU_TRANSFER_TO_HOST   0x5623UL
#define VOSGPU_TRANSFER_FROM_HOST 0x5624UL
#define VOSGPU_SUBMIT_3D          0x5625UL
#define VOSGPU_WAIT_FENCE         0x5626UL
#define VOSGPU_SET_SCANOUT        0x5627UL
#define VOSGPU_FLUSH              0x5628UL

#define CMD_RESOURCE_UNREF          0x0102U
#define CMD_RESOURCE_ATTACH_BACKING 0x0106U
#define CMD_RESOURCE_DETACH_BACKING 0x0107U
#define CMD_GET_CAPSET_INFO         0x0108U
#define CMD_GET_CAPSET              0x0109U
#define CMD_CTX_CREATE              0x0200U
#define CMD_CTX_DESTROY             0x0201U
#define CMD_CTX_ATTACH_RESOURCE     0x0202U
#define CMD_CTX_DETACH_RESOURCE     0x0203U
#define CMD_RESOURCE_CREATE_3D      0x0204U
#define CMD_TRANSFER_TO_HOST_3D     0x0205U
#define CMD_TRANSFER_FROM_HOST_3D   0x0206U
#define CMD_SUBMIT_3D               0x0207U

#define RESP_OK_NODATA       0x1100U
#define RESP_OK_CAPSET_INFO  0x1102U
#define RESP_OK_CAPSET       0x1103U

#define GPU3D_FLAG_FENCE     (1U << 0)
#define GPU3D_CAPSET_VIRGL   1U
#define GPU3D_MAX_RES        256U
#define GPU3D_MAX_RES_PAGES  10240U        // 40 MiB per resource mmap window: a 3840x2400 window
#define GPU3D_SLOT_STRIDE    (GPU3D_MAX_RES_PAGES * PAGE_SIZE)
#define GPU3D_SUBMIT_PAGES   16UL          // 64 KiB command buffer
#define GPU3D_SUBMIT_MAX     (GPU3D_SUBMIT_PAGES * PAGE_SIZE)
#define GPU3D_ENTRY_PAGES    40UL          // 160 KiB -> up to 10240 mem entries, one a page
#define GPU3D_MAX_ENTRIES    ((GPU3D_ENTRY_PAGES * PAGE_SIZE) / sizeof(struct gpu_mem_entry))

struct gpu_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t ring_idx;
    uint8_t pad[3];
};

struct gpu_box {
    uint32_t x, y, z, w, h, d;
};

struct gpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
};

struct cmd_get_capset_info {
    struct gpu_hdr hdr;
    uint32_t capset_index;
    uint32_t padding;
};

struct resp_capset_info {
    struct gpu_hdr hdr;
    uint32_t capset_id;
    uint32_t capset_max_version;
    uint32_t capset_max_size;
    uint32_t padding;
};

struct cmd_ctx_create {
    struct gpu_hdr hdr;
    uint32_t nlen;
    uint32_t context_init;
    char debug_name[64];
};

struct cmd_ctx_resource {
    struct gpu_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
};

struct cmd_resource_create_3d {
    struct gpu_hdr hdr;
    uint32_t resource_id;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t padding;
};

struct cmd_attach_backing_hdr {
    struct gpu_hdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
};

struct cmd_detach_backing {
    struct gpu_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
};

struct cmd_resource_unref {
    struct gpu_hdr hdr;
    uint32_t resource_id;
    uint32_t padding;
};

struct cmd_transfer_3d {
    struct gpu_hdr hdr;
    struct gpu_box box;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
};

struct cmd_submit_3d {
    struct gpu_hdr hdr;
    uint32_t size;
    uint32_t padding;
};

struct vosgpu_caps {
    uint32_t has_virgl;
    uint32_t virgl_version;
    uint32_t num_capsets;
    uint32_t max_capset_size;
};

struct vosgpu_res_create {
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint64_t backing_size;
    uint32_t res_id;
    uint32_t pad;
    uint64_t mmap_offset;
    uint64_t mapped_size;
};

struct vosgpu_transfer {
    uint32_t res_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
    uint64_t offset;
};

struct vosgpu_submit {
    uint64_t cmd_ptr;
    uint32_t size_bytes;
    uint32_t flags;
    uint64_t fence_out;
};

struct vosgpu_rect {
    uint32_t res_id;
    uint32_t x, y, w, h;
};

struct gpu3d_res {
    bool in_use;
    bool contiguous;
    uint32_t res_id;
    size_t nr_pages;
    size_t backing_size;
    paddr_t contig_pa;
    paddr_t *pages; // Per-page array when !contiguous
};

struct gpu3d_ctx {
    struct spinlock lock;
    uint32_t ctx_id;
    uint64_t last_fence;
    uint32_t scanout;   // the resource of this context on the screen, or 0
    struct gpu3d_res res[GPU3D_MAX_RES];
};

static bool gpu3d_ready;
static struct spinlock gpu3d_io_lock = SPINLOCK_INIT("virtio_gpu_3d");
static paddr_t req_pa;
static paddr_t resp_pa;
static paddr_t submit_pa;
static paddr_t entries_pa;
static uint32_t next_ctx_id = 1;
static uint32_t next_res_id = 10; // Keep IDs 1..9 reserved for 2D fb/cursor
static uint64_t next_fence_id = 1;
static struct vosgpu_caps cached_caps;

static void init_hdr(struct gpu_hdr *h, uint32_t type, uint32_t ctx_id, uint64_t fence)
{
    memset(h, 0, sizeof(*h));
    h->type = type;
    h->ctx_id = ctx_id;
    if (fence) {
        h->flags = GPU3D_FLAG_FENCE;
        h->fence_id = fence;
    }
}

static void query_caps_locked(void)
{
    memset(&cached_caps, 0, sizeof(cached_caps));
    cached_caps.has_virgl = 1;
    uint32_t num = virtio_gpu_num_capsets();
    cached_caps.num_capsets = num;
    for (uint32_t i = 0; i < num; i++) {
        struct cmd_get_capset_info *req = (struct cmd_get_capset_info *)(uintptr_t)req_pa;
        struct resp_capset_info *resp = (struct resp_capset_info *)(uintptr_t)resp_pa;
        init_hdr(&req->hdr, CMD_GET_CAPSET_INFO, 0, 0);
        req->capset_index = i;
        req->padding = 0;
        memset(resp, 0, sizeof(*resp));
        if (virtio_gpu_3d_cmd(req_pa, sizeof(*req), resp_pa, sizeof(*resp)) == RESP_OK_CAPSET_INFO) {
            if (resp->capset_id == GPU3D_CAPSET_VIRGL) {
                cached_caps.virgl_version = resp->capset_max_version;
                cached_caps.max_capset_size = resp->capset_max_size;
            }
        }
    }
}

void virtio_gpu_3d_init(void)
{
    if (gpu3d_ready) {
        return;
    }
    req_pa = alloc_pages_try(1);
    resp_pa = alloc_pages_try(1);
    submit_pa = alloc_pages_try(GPU3D_SUBMIT_PAGES);
    entries_pa = alloc_pages_try(GPU3D_ENTRY_PAGES);
    if (!req_pa || !resp_pa || !submit_pa || !entries_pa) {
        printf("[INIT] VirtIO-GPU 3D: scratch allocation failed\n");
        return;
    }
    spin_lock(&gpu3d_io_lock);
    query_caps_locked();
    spin_unlock(&gpu3d_io_lock);
    gpu3d_ready = true;
    printf("[INIT] VirtIO-GPU 3D (virgl v%u, capsets=%u, max_cap=%u) ready on /dev/vosgpu\n",
           cached_caps.virgl_version, cached_caps.num_capsets, cached_caps.max_capset_size);
}

static bool ctx_create_host(uint32_t ctx_id)
{
    spin_lock(&gpu3d_io_lock);
    struct cmd_ctx_create *req = (struct cmd_ctx_create *)(uintptr_t)req_pa;
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;
    init_hdr(&req->hdr, CMD_CTX_CREATE, ctx_id, 0);
    const char *name = "vos-vitra";
    size_t len = sizeof("vos-vitra") - 1;
    req->nlen = (uint32_t)len;
    req->context_init = 0;
    memcpy(req->debug_name, name, len);
    memset(resp, 0, sizeof(*resp));
    uint32_t r = virtio_gpu_3d_cmd(req_pa, sizeof(*req), resp_pa, sizeof(*resp));
    spin_unlock(&gpu3d_io_lock);
    return r == RESP_OK_NODATA;
}

static void ctx_destroy_host(uint32_t ctx_id)
{
    spin_lock(&gpu3d_io_lock);
    struct gpu_hdr *req = (struct gpu_hdr *)(uintptr_t)req_pa;
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;
    init_hdr(req, CMD_CTX_DESTROY, ctx_id, 0);
    memset(resp, 0, sizeof(*resp));
    virtio_gpu_3d_cmd(req_pa, sizeof(*req), resp_pa, sizeof(*resp));
    spin_unlock(&gpu3d_io_lock);
}

static void res_free_pages(struct gpu3d_res *r)
{
    if (r->contiguous && r->contig_pa) {
        free_pages(r->contig_pa, r->nr_pages);
    } else if (r->pages) {
        for (size_t i = 0; i < r->nr_pages; i++) {
            if (r->pages[i]) {
                free_page(r->pages[i]);
            }
        }
        kfree(r->pages);
    }
    memset(r, 0, sizeof(*r));
}

static void res_destroy_host(uint32_t ctx_id, uint32_t res_id)
{
    spin_lock(&gpu3d_io_lock);
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;

    struct cmd_ctx_resource *det = (struct cmd_ctx_resource *)(uintptr_t)req_pa;
    init_hdr(&det->hdr, CMD_CTX_DETACH_RESOURCE, ctx_id, 0);
    det->resource_id = res_id;
    det->padding = 0;
    memset(resp, 0, sizeof(*resp));
    virtio_gpu_3d_cmd(req_pa, sizeof(*det), resp_pa, sizeof(*resp));

    struct cmd_detach_backing *db = (struct cmd_detach_backing *)(uintptr_t)req_pa;
    init_hdr(&db->hdr, CMD_RESOURCE_DETACH_BACKING, 0, 0);
    db->resource_id = res_id;
    db->padding = 0;
    memset(resp, 0, sizeof(*resp));
    virtio_gpu_3d_cmd(req_pa, sizeof(*db), resp_pa, sizeof(*resp));

    struct cmd_resource_unref *un = (struct cmd_resource_unref *)(uintptr_t)req_pa;
    init_hdr(&un->hdr, CMD_RESOURCE_UNREF, 0, 0);
    un->resource_id = res_id;
    un->padding = 0;
    memset(resp, 0, sizeof(*resp));
    virtio_gpu_3d_cmd(req_pa, sizeof(*un), resp_pa, sizeof(*resp));

    spin_unlock(&gpu3d_io_lock);
}

static int find_res_slot_locked(struct gpu3d_ctx *ctx, uint32_t res_id)
{
    for (int i = 0; i < (int)GPU3D_MAX_RES; i++) {
        if (ctx->res[i].in_use && ctx->res[i].res_id == res_id) {
            return i;
        }
    }
    return -1;
}

static int ioctl_res_create(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg)
{
    struct vosgpu_res_create rc;
    if (!copy_from_user(p->root_pt, &rc, arg, sizeof(rc))) {
        return -EFAULT;
    }
    if (rc.width == 0 || rc.height == 0 || rc.depth == 0) {
        return -EINVAL;
    }
    size_t back_bytes = rc.backing_size ? (size_t)rc.backing_size : (size_t)rc.width * rc.height * 4UL;
    size_t nr_pages = align_up(back_bytes, PAGE_SIZE) / PAGE_SIZE;
    if (nr_pages == 0 || nr_pages > GPU3D_MAX_RES_PAGES) {
        return -EINVAL;
    }

    spin_lock(&ctx->lock);
    int slot = -1;
    for (int i = 0; i < (int)GPU3D_MAX_RES; i++) {
        if (!ctx->res[i].in_use) {
            slot = i;
            ctx->res[i].in_use = true;
            break;
        }
    }
    spin_unlock(&ctx->lock);
    if (slot < 0) {
        return -ENOSPC;
    }

    struct gpu3d_res tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.in_use = true;
    tmp.nr_pages = nr_pages;
    tmp.backing_size = nr_pages * PAGE_SIZE;
    tmp.contig_pa = alloc_pages_try(nr_pages);
    if (tmp.contig_pa) {
        tmp.contiguous = true;
        memset((void *)(uintptr_t)tmp.contig_pa, 0, tmp.backing_size);
    } else {
        if (nr_pages > GPU3D_MAX_ENTRIES) {
            spin_lock(&ctx->lock);
            ctx->res[slot].in_use = false;
            spin_unlock(&ctx->lock);
            return -ENOMEM;
        }
        tmp.pages = (paddr_t *)kzalloc(nr_pages * sizeof(paddr_t));
        if (!tmp.pages) {
            spin_lock(&ctx->lock);
            ctx->res[slot].in_use = false;
            spin_unlock(&ctx->lock);
            return -ENOMEM;
        }
        for (size_t i = 0; i < nr_pages; i++) {
            tmp.pages[i] = alloc_pages_try(1);
            if (!tmp.pages[i]) {
                res_free_pages(&tmp);
                spin_lock(&ctx->lock);
                ctx->res[slot].in_use = false;
                spin_unlock(&ctx->lock);
                return -ENOMEM;
            }
            memset((void *)(uintptr_t)tmp.pages[i], 0, PAGE_SIZE);
        }
    }

    uint32_t res_id = __atomic_fetch_add(&next_res_id, 1, __ATOMIC_RELAXED);
    tmp.res_id = res_id;

    spin_lock(&gpu3d_io_lock);
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;

    struct cmd_resource_create_3d *c3 = (struct cmd_resource_create_3d *)(uintptr_t)req_pa;
    init_hdr(&c3->hdr, CMD_RESOURCE_CREATE_3D, 0, 0);
    c3->resource_id = res_id;
    c3->target = rc.target;
    c3->format = rc.format;
    c3->bind = rc.bind;
    c3->width = rc.width;
    c3->height = rc.height;
    c3->depth = rc.depth;
    c3->array_size = rc.array_size ? rc.array_size : 1;
    c3->last_level = rc.last_level;
    c3->nr_samples = rc.nr_samples;
    c3->flags = rc.flags;
    c3->padding = 0;
    memset(resp, 0, sizeof(*resp));
    uint32_t r = virtio_gpu_3d_cmd(req_pa, sizeof(*c3), resp_pa, sizeof(*resp));
    if (r != RESP_OK_NODATA) {
        spin_unlock(&gpu3d_io_lock);
        res_free_pages(&tmp);
        spin_lock(&ctx->lock);
        ctx->res[slot].in_use = false;
        spin_unlock(&ctx->lock);
        return -EIO;
    }

    struct cmd_attach_backing_hdr *ab = (struct cmd_attach_backing_hdr *)(uintptr_t)req_pa;
    struct gpu_mem_entry *ents = (struct gpu_mem_entry *)(uintptr_t)entries_pa;
    uint32_t nents = 0;
    if (tmp.contiguous) {
        ents[0].addr = (uint64_t)tmp.contig_pa;
        ents[0].length = (uint32_t)tmp.backing_size;
        ents[0].padding = 0;
        nents = 1;
    } else {
        for (size_t i = 0; i < tmp.nr_pages; i++) {
            ents[i].addr = (uint64_t)tmp.pages[i];
            ents[i].length = (uint32_t)PAGE_SIZE;
            ents[i].padding = 0;
        }
        nents = (uint32_t)tmp.nr_pages;
    }
    init_hdr(&ab->hdr, CMD_RESOURCE_ATTACH_BACKING, 0, 0);
    ab->resource_id = res_id;
    ab->nr_entries = nents;
    memset(resp, 0, sizeof(*resp));
    r = virtio_gpu_3d_cmd2(req_pa, sizeof(*ab), entries_pa, nents * (uint32_t)sizeof(*ents),
                           resp_pa, sizeof(*resp));
    if (r != RESP_OK_NODATA) {
        struct cmd_resource_unref *un = (struct cmd_resource_unref *)(uintptr_t)req_pa;
        init_hdr(&un->hdr, CMD_RESOURCE_UNREF, 0, 0);
        un->resource_id = res_id;
        un->padding = 0;
        memset(resp, 0, sizeof(*resp));
        virtio_gpu_3d_cmd(req_pa, sizeof(*un), resp_pa, sizeof(*resp));
        spin_unlock(&gpu3d_io_lock);
        res_free_pages(&tmp);
        spin_lock(&ctx->lock);
        ctx->res[slot].in_use = false;
        spin_unlock(&ctx->lock);
        return -EIO;
    }

    struct cmd_ctx_resource *att = (struct cmd_ctx_resource *)(uintptr_t)req_pa;
    init_hdr(&att->hdr, CMD_CTX_ATTACH_RESOURCE, ctx->ctx_id, 0);
    att->resource_id = res_id;
    att->padding = 0;
    memset(resp, 0, sizeof(*resp));
    r = virtio_gpu_3d_cmd(req_pa, sizeof(*att), resp_pa, sizeof(*resp));
    if (r != RESP_OK_NODATA) {
        spin_unlock(&gpu3d_io_lock);
        res_destroy_host(ctx->ctx_id, res_id);
        res_free_pages(&tmp);
        spin_lock(&ctx->lock);
        ctx->res[slot].in_use = false;
        spin_unlock(&ctx->lock);
        return -EIO;
    }
    spin_unlock(&gpu3d_io_lock);

    spin_lock(&ctx->lock);
    ctx->res[slot] = tmp;
    spin_unlock(&ctx->lock);

    rc.res_id = res_id;
    rc.pad = 0;
    rc.mmap_offset = (uint64_t)(uint32_t)slot * GPU3D_SLOT_STRIDE;
    rc.mapped_size = tmp.backing_size;
    return copy_to_user(p->root_pt, arg, &rc, sizeof(rc)) ? 0 : -EFAULT;
}

// Puts the framebuffer back on the screen if one of the context's resources is there
static void scanout_release(struct gpu3d_ctx *ctx, uint32_t res_id)
{
    if (ctx->scanout != 0 && (res_id == 0 || ctx->scanout == res_id)) {
        if (virtio_gpu_scanout_resource() == ctx->scanout) {
            virtio_gpu_scanout_3d(0, 0, 0);
        }
        ctx->scanout = 0;
    }
}

static int ioctl_set_scanout(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg)
{
    struct vosgpu_rect r;
    if (!copy_from_user(p->root_pt, &r, arg, sizeof(r))) {
        return -EFAULT;
    }
    if (r.res_id == 0) {
        scanout_release(ctx, 0);
        return 0;
    }
    spin_lock(&ctx->lock);
    bool ok = find_res_slot_locked(ctx, r.res_id) >= 0;
    spin_unlock(&ctx->lock);
    if (!ok || r.w == 0 || r.h == 0) {
        return ok ? -EINVAL : -ENOENT;
    }
    int err = virtio_gpu_scanout_3d(r.res_id, r.w, r.h);
    if (err == 0) {
        ctx->scanout = r.res_id;
    }
    return err;
}

static int ioctl_flush(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg)
{
    struct vosgpu_rect r;
    if (!copy_from_user(p->root_pt, &r, arg, sizeof(r))) {
        return -EFAULT;
    }
    if (r.res_id == 0 || r.res_id != ctx->scanout) {
        return -EINVAL;
    }
    return virtio_gpu_flush_3d(r.res_id, r.x, r.y, r.w, r.h);
}

static int ioctl_res_destroy(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg)
{
    uint32_t res_id = 0;
    if (!copy_from_user(p->root_pt, &res_id, arg, sizeof(res_id))) {
        return -EFAULT;
    }
    struct gpu3d_res saved;
    spin_lock(&ctx->lock);
    int slot = find_res_slot_locked(ctx, res_id);
    if (slot < 0) {
        spin_unlock(&ctx->lock);
        return -ENOENT;
    }
    saved = ctx->res[slot];
    memset(&ctx->res[slot], 0, sizeof(saved));
    spin_unlock(&ctx->lock);
    scanout_release(ctx, saved.res_id);

    res_destroy_host(ctx->ctx_id, saved.res_id);
    res_free_pages(&saved);
    return 0;
}

static int ioctl_transfer(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg, bool from_host)
{
    struct vosgpu_transfer tr;
    if (!copy_from_user(p->root_pt, &tr, arg, sizeof(tr))) {
        return -EFAULT;
    }
    spin_lock(&ctx->lock);
    bool ok = find_res_slot_locked(ctx, tr.res_id) >= 0;
    spin_unlock(&ctx->lock);
    if (!ok) {
        return -ENOENT;
    }

    uint64_t fence = __atomic_fetch_add(&next_fence_id, 1, __ATOMIC_RELAXED);
    spin_lock(&gpu3d_io_lock);
    struct cmd_transfer_3d *req = (struct cmd_transfer_3d *)(uintptr_t)req_pa;
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;
    init_hdr(&req->hdr, from_host ? CMD_TRANSFER_FROM_HOST_3D : CMD_TRANSFER_TO_HOST_3D,
             ctx->ctx_id, from_host ? fence : 0);
    req->box = (struct gpu_box){tr.x, tr.y, tr.z, tr.w, tr.h, tr.d ? tr.d : 1};
    req->offset = tr.offset;
    req->resource_id = tr.res_id;
    req->level = tr.level;
    req->stride = tr.stride;
    req->layer_stride = tr.layer_stride;
    memset(resp, 0, sizeof(*resp));
    uint32_t r = virtio_gpu_3d_cmd(req_pa, sizeof(*req), resp_pa, sizeof(*resp));
    spin_unlock(&gpu3d_io_lock);
    if (r != RESP_OK_NODATA) {
        return -EIO;
    }
    if (from_host) {
        spin_lock(&ctx->lock);
        if (fence > ctx->last_fence) {
            ctx->last_fence = fence;
        }
        spin_unlock(&ctx->lock);
    }
    return 0;
}

static int ioctl_submit_3d(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg)
{
    struct vosgpu_submit sub;
    if (!copy_from_user(p->root_pt, &sub, arg, sizeof(sub))) {
        return -EFAULT;
    }
    if (sub.size_bytes == 0 || (sub.size_bytes & 3U) != 0 || sub.size_bytes > GPU3D_SUBMIT_MAX) {
        return -EINVAL;
    }
    uint64_t fence = __atomic_fetch_add(&next_fence_id, 1, __ATOMIC_RELAXED);

    spin_lock(&gpu3d_io_lock);
    if (!copy_from_user(p->root_pt, (void *)(uintptr_t)submit_pa, (vaddr_t)sub.cmd_ptr, sub.size_bytes)) {
        spin_unlock(&gpu3d_io_lock);
        return -EFAULT;
    }
    struct cmd_submit_3d *req = (struct cmd_submit_3d *)(uintptr_t)req_pa;
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;
    init_hdr(&req->hdr, CMD_SUBMIT_3D, ctx->ctx_id, fence);
    req->size = sub.size_bytes;
    req->padding = 0;
    memset(resp, 0, sizeof(*resp));
    uint32_t r = virtio_gpu_3d_cmd2(req_pa, sizeof(*req), submit_pa, sub.size_bytes,
                                    resp_pa, sizeof(*resp));
    spin_unlock(&gpu3d_io_lock);
    if (r != RESP_OK_NODATA) {
        return -EIO;
    }
    spin_lock(&ctx->lock);
    if (fence > ctx->last_fence) {
        ctx->last_fence = fence;
    }
    spin_unlock(&ctx->lock);
    sub.fence_out = fence;
    return copy_to_user(p->root_pt, arg, &sub, sizeof(sub)) ? 0 : -EFAULT;
}

static int gpu3d_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    struct gpu3d_ctx *ctx = (struct gpu3d_ctx *)vn->priv;
    struct process *p = proc_current();
    if (!ctx || !p) {
        return -EINVAL;
    }
    switch (req) {
    case VOSGPU_GET_CAPS:
        return copy_to_user(p->root_pt, arg, &cached_caps, sizeof(cached_caps)) ? 0 : -EFAULT;
    case VOSGPU_RES_CREATE:
        return ioctl_res_create(ctx, p, arg);
    case VOSGPU_RES_DESTROY:
        return ioctl_res_destroy(ctx, p, arg);
    case VOSGPU_TRANSFER_TO_HOST:
        return ioctl_transfer(ctx, p, arg, false);
    case VOSGPU_TRANSFER_FROM_HOST:
        return ioctl_transfer(ctx, p, arg, true);
    case VOSGPU_SUBMIT_3D:
        return ioctl_submit_3d(ctx, p, arg);
    case VOSGPU_WAIT_FENCE:
        // Commands run synchronously on the control queue today, so every returned fence is done.
        return 0;
    case VOSGPU_SET_SCANOUT:
        return ioctl_set_scanout(ctx, p, arg);
    case VOSGPU_FLUSH:
        return ioctl_flush(ctx, p, arg);
    default:
        return -ENOTTY;
    }
}

static int gpu3d_get_page(struct vnode *vn, size_t index, paddr_t *out)
{
    struct gpu3d_ctx *ctx = (struct gpu3d_ctx *)vn->priv;
    if (!ctx) {
        return -ENXIO;
    }
    size_t slot = index / GPU3D_MAX_RES_PAGES;
    size_t pg = index % GPU3D_MAX_RES_PAGES;
    if (slot >= GPU3D_MAX_RES) {
        return -ENXIO;
    }
    spin_lock(&ctx->lock);
    struct gpu3d_res *r = &ctx->res[slot];
    if (!r->in_use || pg >= r->nr_pages) {
        spin_unlock(&ctx->lock);
        return -ENXIO;
    }
    paddr_t pa = r->contiguous ? r->contig_pa + pg * PAGE_SIZE : r->pages[pg];
    page_get(pa);
    spin_unlock(&ctx->lock);
    *out = pa;
    return 0;
}

static void gpu3d_release(struct vnode *vn)
{
    struct gpu3d_ctx *ctx = (struct gpu3d_ctx *)vn->priv;
    if (ctx) {
        scanout_release(ctx, 0);
        for (int i = 0; i < (int)GPU3D_MAX_RES; i++) {
            if (ctx->res[i].in_use) {
                res_destroy_host(ctx->ctx_id, ctx->res[i].res_id);
                res_free_pages(&ctx->res[i]);
            }
        }
        ctx_destroy_host(ctx->ctx_id);
        kfree(ctx);
    }
    kfree(vn);
}

static const struct vnode_ops gpu3d_inst_ops = {
    .ioctl = gpu3d_ioctl,
    .get_page = gpu3d_get_page,
    .release = gpu3d_release,
};

static int gpu3d_open(struct vnode **vn, int flags)
{
    (void)flags;
    if (!gpu3d_ready) {
        return -ENODEV;
    }
    struct gpu3d_ctx *ctx = (struct gpu3d_ctx *)kzalloc(sizeof(*ctx));
    if (!ctx) {
        return -ENOMEM;
    }
    spin_init(&ctx->lock, "gpu3d_ctx");
    ctx->ctx_id = __atomic_fetch_add(&next_ctx_id, 1, __ATOMIC_RELAXED);
    if (!ctx_create_host(ctx->ctx_id)) {
        kfree(ctx);
        return -EIO;
    }
    struct vnode *inst = (struct vnode *)kzalloc(sizeof(*inst));
    if (!inst) {
        ctx_destroy_host(ctx->ctx_id);
        kfree(ctx);
        return -ENOMEM;
    }
    vnode_init(inst, (*vn)->mode);
    inst->dev = DEV_DEVFS;
    inst->ino = (*vn)->ino;
    inst->rdev = (*vn)->rdev;
    inst->nlink = 0;
    inst->ops = &gpu3d_inst_ops;
    inst->priv = ctx;
    vnode_put(*vn);
    *vn = inst;
    return 0;
}

static const struct vnode_ops gpu3d_root_ops = {
    .open = gpu3d_open,
};

const struct vnode_ops *virtio_gpu_3d_ops(void)
{
    return &gpu3d_root_ops;
}
