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
#include "trap.h"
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
#define CMD_RESOURCE_CREATE_BLOB    0x010cU
#define CMD_CTX_CREATE              0x0200U

#define VOSGPU_CAP_BLOB             (1U << 0)
#define VOSGPU_CAP_CTX_INIT         (1U << 1)
#define VOSGPU_CAP_ASYNC_SUBMIT     (1U << 2)
#define VOSGPU_RES_FLAG_BLOB        (1U << 0)
#define VOSGPU_SUBMIT_ASYNC         (1U << 0)
#define GPU3D_ASYNC_SLOTS           2U
#define VIRTIO_GPU_BLOB_MEM_GUEST   1U
#define VIRTIO_GPU_BLOB_FLAG_MAPPABLE 1U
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
#define GPU3D_MAX_RES_BYTES  ((uint64_t)GPU3D_MAX_RES_PAGES * PAGE_SIZE)
#define GPU3D_SLOT_STRIDE    (GPU3D_MAX_RES_PAGES * PAGE_SIZE)
#define GPU3D_SUBMIT_PAGES   16UL          // 64 KiB command buffer
#define GPU3D_SUBMIT_MAX     (GPU3D_SUBMIT_PAGES * PAGE_SIZE)
#define GPU3D_ENTRY_PAGES    40UL          // 160 KiB -> up to 10240 mem entries, one a page
#define GPU3D_MAX_ENTRIES    ((GPU3D_ENTRY_PAGES * PAGE_SIZE) / sizeof(struct gpu_mem_entry))
#define GPU3D_MIN_RES_ID     10U           // Keep IDs 1..9 reserved for 2D fb/cursor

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
    uint32_t features;
};

struct cmd_resource_create_blob {
    struct gpu_hdr hdr;
    uint32_t resource_id;
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t nr_entries;
    uint64_t blob_id;
    uint64_t size;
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

struct res_meta {
    uint32_t target;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    size_t backing_size;
};

struct gpu3d_res {
    bool in_use;
    bool ready;
    bool destroying;
    bool contiguous;
    uint32_t busy;
    uint32_t res_id;
    uint32_t target;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    size_t nr_pages;
    size_t backing_size;
    paddr_t contig_pa;
    paddr_t *pages; // Per-page array when !contiguous
};

struct gpu3d_ctx {
    struct spinlock lock;
    int res_wait;       // Sleep channel for destroy waiting on busy == 0
    uint32_t ctx_id;
    uint64_t last_fence;
    uint32_t scanout;   // The resource of this context on the screen, or 0
    struct gpu3d_res res[GPU3D_MAX_RES];
};

static bool gpu3d_ready;
static bool gpu3d_async_ready;
// Sleeping mutex serializing shared 3D scratch buffers and command ordering.
// Lock order: gpu3d_io_lock never nests with ctx->lock (ctx->lock is a leaf spinlock).
static struct mutex gpu3d_io_lock = MUTEX_INIT("virtio_gpu_3d");
static paddr_t req_pa;
static paddr_t resp_pa;
static paddr_t submit_pa;
static paddr_t entries_pa;
static paddr_t async_ctrl_pa;
static paddr_t async_submit_pa[GPU3D_ASYNC_SLOTS];
static uint32_t next_ctx_id = 1;
static uint32_t next_res_id = GPU3D_MIN_RES_ID;
static uint64_t next_fence_id = 1;
static struct vosgpu_caps cached_caps;

static uint32_t alloc_ctx_id(void)
{
    uint32_t cur = __atomic_load_n(&next_ctx_id, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t id = cur ? cur : 1U;
        uint32_t next = id + 1U;
        if (next == 0) {
            next = 1U;
        }
        if (__atomic_compare_exchange_n(&next_ctx_id, &cur, next, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return id;
        }
    }
}

static uint32_t alloc_res_id(void)
{
    uint32_t cur = __atomic_load_n(&next_res_id, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t id = cur < GPU3D_MIN_RES_ID ? GPU3D_MIN_RES_ID : cur;
        uint32_t next = id + 1U;
        if (next < GPU3D_MIN_RES_ID) {
            next = GPU3D_MIN_RES_ID;
        }
        if (__atomic_compare_exchange_n(&next_res_id, &cur, next, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return id;
        }
    }
}

// Called only while holding gpu3d_io_lock so fence IDs match host submission order.
static uint64_t alloc_fence_id_locked(void)
{
    uint64_t f = ++next_fence_id;
    if (f == 0) {
        f = ++next_fence_id;
    }
    return f;
}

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
    async_ctrl_pa = alloc_pages_try(1);
    bool async_ok = (async_ctrl_pa != 0);
    for (uint32_t i = 0; i < GPU3D_ASYNC_SLOTS; i++) {
        if (async_ok) {
            async_submit_pa[i] = alloc_pages_try(GPU3D_SUBMIT_PAGES);
            if (!async_submit_pa[i]) {
                async_ok = false;
            }
        }
    }
    if (!async_ok) {
        for (uint32_t i = 0; i < GPU3D_ASYNC_SLOTS; i++) {
            if (async_submit_pa[i]) {
                free_pages(async_submit_pa[i], GPU3D_SUBMIT_PAGES);
                async_submit_pa[i] = 0;
            }
        }
        if (async_ctrl_pa) {
            free_page(async_ctrl_pa);
            async_ctrl_pa = 0;
        }
    }
    gpu3d_async_ready = async_ok;
    mutex_lock(&gpu3d_io_lock);
    query_caps_locked();
    mutex_unlock(&gpu3d_io_lock);
    gpu3d_ready = true;
    printf("[INIT] VirtIO-GPU 3D (virgl v%u, capsets=%u, max_cap=%u) ready on /dev/vosgpu\n",
           cached_caps.virgl_version, cached_caps.num_capsets, cached_caps.max_capset_size);
}

static bool ctx_create_host(uint32_t ctx_id)
{
    mutex_lock(&gpu3d_io_lock);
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
    mutex_unlock(&gpu3d_io_lock);
    return r == RESP_OK_NODATA;
}

static void ctx_destroy_host(uint32_t ctx_id)
{
    mutex_lock(&gpu3d_io_lock);
    struct gpu_hdr *req = (struct gpu_hdr *)(uintptr_t)req_pa;
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;
    init_hdr(req, CMD_CTX_DESTROY, ctx_id, 0);
    memset(resp, 0, sizeof(*resp));
    virtio_gpu_3d_cmd(req_pa, sizeof(*req), resp_pa, sizeof(*resp));
    mutex_unlock(&gpu3d_io_lock);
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

static void res_detach_and_unref_locked(uint32_t res_id)
{
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;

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
}

static void res_destroy_host(uint32_t ctx_id, uint32_t res_id)
{
    mutex_lock(&gpu3d_io_lock);
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;

    struct cmd_ctx_resource *det = (struct cmd_ctx_resource *)(uintptr_t)req_pa;
    init_hdr(&det->hdr, CMD_CTX_DETACH_RESOURCE, ctx_id, 0);
    det->resource_id = res_id;
    det->padding = 0;
    memset(resp, 0, sizeof(*resp));
    virtio_gpu_3d_cmd(req_pa, sizeof(*det), resp_pa, sizeof(*resp));

    res_detach_and_unref_locked(res_id);
    mutex_unlock(&gpu3d_io_lock);
}

static int find_res_slot_locked(struct gpu3d_ctx *ctx, uint32_t res_id)
{
    if (res_id == 0) {
        return -1;
    }
    for (int i = 0; i < (int)GPU3D_MAX_RES; i++) {
        struct gpu3d_res *r = &ctx->res[i];
        if (r->in_use && r->ready && !r->destroying && r->res_id == res_id) {
            return i;
        }
    }
    return -1;
}

static bool res_pin(struct gpu3d_ctx *ctx, uint32_t res_id, int *slot_out, struct res_meta *meta_out)
{
    spin_lock(&ctx->lock);
    int slot = find_res_slot_locked(ctx, res_id);
    if (slot < 0) {
        spin_unlock(&ctx->lock);
        return false;
    }
    struct gpu3d_res *r = &ctx->res[slot];
    r->busy++;
    if (slot_out) {
        *slot_out = slot;
    }
    if (meta_out) {
        meta_out->target = r->target;
        meta_out->width = r->width;
        meta_out->height = r->height;
        meta_out->depth = r->depth;
        meta_out->array_size = r->array_size;
        meta_out->last_level = r->last_level;
        meta_out->backing_size = r->backing_size;
    }
    spin_unlock(&ctx->lock);
    return true;
}

static void res_unpin(struct gpu3d_ctx *ctx, int slot)
{
    spin_lock(&ctx->lock);
    struct gpu3d_res *r = &ctx->res[slot];
    bool wake = false;
    if (r->busy > 0) {
        r->busy--;
        if (r->busy == 0 && r->destroying) {
            wake = true;
        }
    }
    spin_unlock(&ctx->lock);
    if (wake) {
        proc_wakeup(&ctx->res_wait);
    }
}

// Puts the framebuffer back on the screen if one of the context's resources is there.
static void scanout_release(struct gpu3d_ctx *ctx, uint32_t res_id)
{
    uint32_t cur = 0;
    spin_lock(&ctx->lock);
    if (ctx->scanout != 0 && (res_id == 0 || ctx->scanout == res_id)) {
        cur = ctx->scanout;
        ctx->scanout = 0;
    }
    spin_unlock(&ctx->lock);
    if (cur != 0 && virtio_gpu_scanout_resource() == cur) {
        virtio_gpu_scanout_3d(0, 0, 0);
    }
}

static int ioctl_res_create(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg)
{
    struct vosgpu_res_create rc;
    if (!copy_from_user(p->root_pt, &rc, arg, sizeof(rc))) {
        return -EFAULT;
    }
    if (rc.width == 0 || rc.height == 0 || rc.depth == 0 || rc.last_level >= 32) {
        return -EINVAL;
    }

    uint64_t back_bytes = 0;
    if (rc.backing_size != 0) {
        if (rc.backing_size > GPU3D_MAX_RES_BYTES) {
            return -EINVAL;
        }
        back_bytes = rc.backing_size;
    } else {
        uint64_t tmp_bytes = 0;
        if (__builtin_mul_overflow((uint64_t)rc.width, (uint64_t)rc.height, &tmp_bytes) ||
            __builtin_mul_overflow(tmp_bytes, (uint64_t)rc.depth, &tmp_bytes) ||
            __builtin_mul_overflow(tmp_bytes, 4ULL, &tmp_bytes) ||
            tmp_bytes == 0 || tmp_bytes > GPU3D_MAX_RES_BYTES) {
            return -EINVAL;
        }
        back_bytes = tmp_bytes;
    }
    size_t nr_pages = align_up((size_t)back_bytes, PAGE_SIZE) / PAGE_SIZE;
    if (nr_pages == 0 || nr_pages > GPU3D_MAX_RES_PAGES) {
        return -EINVAL;
    }

    spin_lock(&ctx->lock);
    int slot = -1;
    for (int i = 0; i < (int)GPU3D_MAX_RES; i++) {
        if (!ctx->res[i].in_use) {
            slot = i;
            memset(&ctx->res[i], 0, sizeof(ctx->res[i]));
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
    tmp.ready = true;
    tmp.target = rc.target;
    tmp.width = rc.width;
    tmp.height = rc.height;
    tmp.depth = rc.depth;
    tmp.array_size = rc.array_size ? rc.array_size : 1;
    tmp.last_level = rc.last_level;
    tmp.nr_pages = nr_pages;
    tmp.backing_size = nr_pages * PAGE_SIZE;
    tmp.contig_pa = alloc_pages_try(nr_pages);
    if (tmp.contig_pa) {
        tmp.contiguous = true;
    } else {
        if (nr_pages > GPU3D_MAX_ENTRIES) {
            spin_lock(&ctx->lock);
            memset(&ctx->res[slot], 0, sizeof(ctx->res[slot]));
            spin_unlock(&ctx->lock);
            return -ENOMEM;
        }
        tmp.pages = (paddr_t *)kzalloc(nr_pages * sizeof(paddr_t));
        if (!tmp.pages) {
            spin_lock(&ctx->lock);
            memset(&ctx->res[slot], 0, sizeof(ctx->res[slot]));
            spin_unlock(&ctx->lock);
            return -ENOMEM;
        }
        for (size_t i = 0; i < nr_pages; i++) {
            tmp.pages[i] = alloc_pages_try(1);
            if (!tmp.pages[i]) {
                res_free_pages(&tmp);
                spin_lock(&ctx->lock);
                memset(&ctx->res[slot], 0, sizeof(ctx->res[slot]));
                spin_unlock(&ctx->lock);
                return -ENOMEM;
            }
        }
    }

    uint32_t res_id = alloc_res_id();
    tmp.res_id = res_id;

    mutex_lock(&gpu3d_io_lock);
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;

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

    bool created_blob = false;
    if ((rc.flags & VOSGPU_RES_FLAG_BLOB) && virtio_gpu_has_blob()) {
        struct cmd_resource_create_blob *cb = (struct cmd_resource_create_blob *)(uintptr_t)req_pa;
        init_hdr(&cb->hdr, CMD_RESOURCE_CREATE_BLOB, ctx->ctx_id, 0);
        cb->resource_id = res_id;
        cb->blob_mem = VIRTIO_GPU_BLOB_MEM_GUEST;
        cb->blob_flags = VIRTIO_GPU_BLOB_FLAG_MAPPABLE;
        cb->nr_entries = nents;
        cb->blob_id = 0;
        cb->size = (uint64_t)tmp.backing_size;
        memset(resp, 0, sizeof(*resp));
        uint32_t br = virtio_gpu_3d_cmd2(req_pa, sizeof(*cb),
                                         entries_pa, nents * (uint32_t)sizeof(struct gpu_mem_entry),
                                         resp_pa, sizeof(*resp));
        if (br == RESP_OK_NODATA) {
            created_blob = true;
        }
    }

    uint32_t r = RESP_OK_NODATA;
    if (!created_blob) {
        struct cmd_resource_create_3d *c3 = (struct cmd_resource_create_3d *)(uintptr_t)req_pa;
        init_hdr(&c3->hdr, CMD_RESOURCE_CREATE_3D, 0, 0);
        c3->resource_id = res_id;
        c3->target = rc.target;
        c3->format = rc.format;
        c3->bind = rc.bind;
        c3->width = rc.width;
        c3->height = rc.height;
        c3->depth = rc.depth;
        c3->array_size = tmp.array_size;
        c3->last_level = rc.last_level;
        c3->nr_samples = rc.nr_samples;
        c3->flags = rc.flags & ~VOSGPU_RES_FLAG_BLOB;
        c3->padding = 0;
        memset(resp, 0, sizeof(*resp));
        r = virtio_gpu_3d_cmd(req_pa, sizeof(*c3), resp_pa, sizeof(*resp));
        if (r != RESP_OK_NODATA) {
            mutex_unlock(&gpu3d_io_lock);
            res_free_pages(&tmp);
            spin_lock(&ctx->lock);
            memset(&ctx->res[slot], 0, sizeof(ctx->res[slot]));
            spin_unlock(&ctx->lock);
            return -EIO;
        }

        struct cmd_attach_backing_hdr *ab = (struct cmd_attach_backing_hdr *)(uintptr_t)req_pa;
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
            mutex_unlock(&gpu3d_io_lock);
            res_free_pages(&tmp);
            spin_lock(&ctx->lock);
            memset(&ctx->res[slot], 0, sizeof(ctx->res[slot]));
            spin_unlock(&ctx->lock);
            return -EIO;
        }
    }

    struct cmd_ctx_resource *att = (struct cmd_ctx_resource *)(uintptr_t)req_pa;
    init_hdr(&att->hdr, CMD_CTX_ATTACH_RESOURCE, ctx->ctx_id, 0);
    att->resource_id = res_id;
    att->padding = 0;
    memset(resp, 0, sizeof(*resp));
    r = virtio_gpu_3d_cmd(req_pa, sizeof(*att), resp_pa, sizeof(*resp));
    if (r != RESP_OK_NODATA) {
        res_detach_and_unref_locked(res_id);
        mutex_unlock(&gpu3d_io_lock);
        res_free_pages(&tmp);
        spin_lock(&ctx->lock);
        memset(&ctx->res[slot], 0, sizeof(ctx->res[slot]));
        spin_unlock(&ctx->lock);
        return -EIO;
    }
    mutex_unlock(&gpu3d_io_lock);

    spin_lock(&ctx->lock);
    ctx->res[slot] = tmp;
    spin_unlock(&ctx->lock);

    rc.res_id = res_id;
    rc.pad = 0;
    rc.mmap_offset = (uint64_t)(uint32_t)slot * GPU3D_SLOT_STRIDE;
    rc.mapped_size = tmp.backing_size;
    if (!copy_to_user(p->root_pt, arg, &rc, sizeof(rc))) {
        struct gpu3d_res saved;
        spin_lock(&ctx->lock);
        ctx->res[slot].destroying = true;
        while (ctx->res[slot].busy > 0) {
            proc_sleep(&ctx->res_wait, &ctx->lock, 0, false);
        }
        saved = ctx->res[slot];
        memset(&ctx->res[slot], 0, sizeof(saved));
        spin_unlock(&ctx->lock);
        res_destroy_host(ctx->ctx_id, saved.res_id);
        res_free_pages(&saved);
        return -EFAULT;
    }
    return 0;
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
    if (r.w == 0 || r.h == 0) {
        return -EINVAL;
    }
    int slot = -1;
    if (!res_pin(ctx, r.res_id, &slot, NULL)) {
        return -ENOENT;
    }
    int err = virtio_gpu_scanout_3d(r.res_id, r.w, r.h);
    if (err == 0) {
        spin_lock(&ctx->lock);
        ctx->scanout = r.res_id;
        spin_unlock(&ctx->lock);
    }
    res_unpin(ctx, slot);
    return err;
}

static uint64_t ctx_last_fence(struct gpu3d_ctx *ctx)
{
    spin_lock(&ctx->lock);
    uint64_t f = ctx->last_fence;
    spin_unlock(&ctx->lock);
    return f;
}

static int ioctl_flush(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg)
{
    struct vosgpu_rect r;
    if (!copy_from_user(p->root_pt, &r, arg, sizeof(r))) {
        return -EFAULT;
    }
    if (r.res_id == 0) {
        return -EINVAL;
    }
    spin_lock(&ctx->lock);
    uint32_t active = ctx->scanout;
    spin_unlock(&ctx->lock);
    if (r.res_id != active) {
        return -EINVAL;
    }
    virtio_gpu_3d_wait_fence(ctx_last_fence(ctx));
    int slot = -1;
    if (!res_pin(ctx, r.res_id, &slot, NULL)) {
        return -ENOENT;
    }
    int err = virtio_gpu_flush_3d(r.res_id, r.x, r.y, r.w, r.h);
    res_unpin(ctx, slot);
    return err;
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
    ctx->res[slot].destroying = true;
    while (ctx->res[slot].busy > 0) {
        proc_sleep(&ctx->res_wait, &ctx->lock, 0, false);
    }
    saved = ctx->res[slot];
    uint64_t last_f = ctx->last_fence;
    memset(&ctx->res[slot], 0, sizeof(saved));
    spin_unlock(&ctx->lock);

    virtio_gpu_3d_wait_fence(last_f);
    scanout_release(ctx, saved.res_id);
    res_destroy_host(ctx->ctx_id, saved.res_id);
    res_free_pages(&saved);
    return 0;
}

static bool validate_transfer_box(const struct res_meta *m, const struct vosgpu_transfer *tr)
{
    if (tr->w == 0 || tr->h == 0 || tr->level > m->last_level) {
        return false;
    }
    uint32_t d = tr->d ? tr->d : 1U;
    uint32_t mw = m->width >> tr->level;
    uint32_t mh = m->height >> tr->level;
    uint32_t md = m->depth >> tr->level;
    if (!mw) mw = 1;
    if (!mh) mh = 1;
    if (!md) md = 1;
    uint32_t max_z = m->array_size > 1 ? m->array_size : md;

    if ((uint64_t)tr->x + tr->w > mw ||
        (uint64_t)tr->y + tr->h > mh ||
        (uint64_t)tr->z + d > max_z) {
        return false;
    }
    if (tr->offset >= m->backing_size) {
        return false;
    }

    uint64_t row_span = 0;
    uint64_t layer_span = 0;
    uint64_t end = 0;
    if (tr->h > 1 && tr->stride > 0) {
        if (__builtin_mul_overflow((uint64_t)(tr->h - 1U), (uint64_t)tr->stride, &row_span)) {
            return false;
        }
    }
    if (d > 1 && tr->layer_stride > 0) {
        if (__builtin_mul_overflow((uint64_t)(d - 1U), (uint64_t)tr->layer_stride, &layer_span)) {
            return false;
        }
    }
    uint64_t last_row = (tr->x == 0 && tr->w == mw && tr->stride > 0)
                        ? (uint64_t)tr->stride
                        : (uint64_t)tr->w;
    if (__builtin_add_overflow(tr->offset, layer_span, &end) ||
        __builtin_add_overflow(end, row_span, &end) ||
        __builtin_add_overflow(end, last_row, &end) ||
        end > m->backing_size) {
        return false;
    }
    return true;
}

static int ioctl_transfer(struct gpu3d_ctx *ctx, struct process *p, vaddr_t arg, bool from_host)
{
    struct vosgpu_transfer tr;
    if (!copy_from_user(p->root_pt, &tr, arg, sizeof(tr))) {
        return -EFAULT;
    }
    int slot = -1;
    struct res_meta meta;
    if (!res_pin(ctx, tr.res_id, &slot, &meta)) {
        return -ENOENT;
    }
    if (!validate_transfer_box(&meta, &tr)) {
        res_unpin(ctx, slot);
        return -EINVAL;
    }

    if (from_host) {
        virtio_gpu_3d_wait_fence(ctx_last_fence(ctx));
    }

    mutex_lock(&gpu3d_io_lock);
    uint64_t fence = from_host ? alloc_fence_id_locked() : 0;
    struct cmd_transfer_3d *req = (struct cmd_transfer_3d *)(uintptr_t)req_pa;
    struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;
    init_hdr(&req->hdr, from_host ? CMD_TRANSFER_FROM_HOST_3D : CMD_TRANSFER_TO_HOST_3D,
             ctx->ctx_id, fence);
    req->box = (struct gpu_box){tr.x, tr.y, tr.z, tr.w, tr.h, tr.d ? tr.d : 1U};
    req->offset = tr.offset;
    req->resource_id = tr.res_id;
    req->level = tr.level;
    req->stride = tr.stride;
    req->layer_stride = tr.layer_stride;
    memset(resp, 0, sizeof(*resp));
    uint32_t r = virtio_gpu_3d_cmd(req_pa, sizeof(*req), resp_pa, sizeof(*resp));
    mutex_unlock(&gpu3d_io_lock);

    res_unpin(ctx, slot);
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

    uint64_t fence = 0;
    if ((sub.flags & VOSGPU_SUBMIT_ASYNC) && gpu3d_async_ready) {
        mutex_lock(&gpu3d_io_lock);
        int slot = virtio_gpu_3d_async_acquire();
        if (!copy_from_user(p->root_pt, (void *)(uintptr_t)async_submit_pa[slot],
                            (vaddr_t)sub.cmd_ptr, sub.size_bytes)) {
            mutex_unlock(&gpu3d_io_lock);
            return -EFAULT;
        }
        fence = alloc_fence_id_locked();
        paddr_t r_pa = async_ctrl_pa + (paddr_t)slot * 256U;
        paddr_t rp_pa = r_pa + 128U;
        struct cmd_submit_3d *req = (struct cmd_submit_3d *)(uintptr_t)r_pa;
        struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)rp_pa;
        init_hdr(&req->hdr, CMD_SUBMIT_3D, ctx->ctx_id, fence);
        req->size = sub.size_bytes;
        req->padding = 0;
        memset(resp, 0, sizeof(*resp));
        virtio_gpu_3d_async_submit(slot, r_pa, sizeof(*req),
                                   async_submit_pa[slot], sub.size_bytes,
                                   rp_pa, sizeof(*resp), fence);
        mutex_unlock(&gpu3d_io_lock);
    } else {
        mutex_lock(&gpu3d_io_lock);
        if (!copy_from_user(p->root_pt, (void *)(uintptr_t)submit_pa,
                            (vaddr_t)sub.cmd_ptr, sub.size_bytes)) {
            mutex_unlock(&gpu3d_io_lock);
            return -EFAULT;
        }
        fence = alloc_fence_id_locked();
        struct cmd_submit_3d *req = (struct cmd_submit_3d *)(uintptr_t)req_pa;
        struct gpu_hdr *resp = (struct gpu_hdr *)(uintptr_t)resp_pa;
        init_hdr(&req->hdr, CMD_SUBMIT_3D, ctx->ctx_id, fence);
        req->size = sub.size_bytes;
        req->padding = 0;
        memset(resp, 0, sizeof(*resp));
        uint64_t t0 = monotonic_ns();
        uint32_t r = virtio_gpu_3d_cmd2(req_pa, sizeof(*req), submit_pa, sub.size_bytes,
                                        resp_pa, sizeof(*resp));
        uint64_t t1 = monotonic_ns();
        mutex_unlock(&gpu3d_io_lock);

        if (r != RESP_OK_NODATA) {
            return -EIO;
        }
        virtio_gpu_record_flush_time((uint32_t)fence, 0U, t0, t1, 1U /* VOSFB_FLUSH_TIME_3D */);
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
        cached_caps.features = 0U;
        if (virtio_gpu_has_blob()) {
            cached_caps.features |= VOSGPU_CAP_BLOB;
        }
        if (virtio_gpu_has_ctx_init()) {
            cached_caps.features |= VOSGPU_CAP_CTX_INIT;
        }
        if (gpu3d_async_ready) {
            cached_caps.features |= VOSGPU_CAP_ASYNC_SUBMIT;
        }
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
    case VOSGPU_WAIT_FENCE: {
        uint64_t fence = 0;
        if (!copy_from_user(p->root_pt, &fence, arg, sizeof(fence))) {
            return -EFAULT;
        }
        virtio_gpu_3d_wait_fence(fence);
        return 0;
    }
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
    if (!r->in_use || !r->ready || r->destroying || pg >= r->nr_pages) {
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
        virtio_gpu_3d_wait_fence(ctx->last_fence);
        scanout_release(ctx, 0);
        for (int i = 0; i < (int)GPU3D_MAX_RES; i++) {
            if (ctx->res[i].in_use) {
                if (ctx->res[i].ready) {
                    res_destroy_host(ctx->ctx_id, ctx->res[i].res_id);
                }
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
    ctx->ctx_id = alloc_ctx_id();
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
