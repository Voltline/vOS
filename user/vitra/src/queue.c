// queue.c - submission: runs command lists. A pass collects its draws, then runs the front end
// (vertex.c, clip.c, setup.c, bin.c) on the submitting thread and the tiles on all workers:
// each tile is loaded or cleared, rasterized (raster.c), and stored, with any MSAA resolve.
// Submission without a fence drains queued work and runs synchronously; submission with a
// fence runs asynchronously on the device's submission thread.
#define _GNU_SOURCE
#include "internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---- fences ----

vitra_result vitra_fence_create(vitra_device *dev, vitra_fence **out)
{
    if (!dev || !out) return VITRA_ERROR_INVALID;
    vitra_fence *f = calloc(1, sizeof(*f));
    if (!f) return VITRA_ERROR_OUT_OF_MEMORY;
    pthread_mutex_init(&f->lock, NULL);
    pthread_cond_init(&f->cond, NULL);
    *out = f;
    return VITRA_OK;
}

static void fence_signal(vitra_fence *f, vitra_result r)
{
    pthread_mutex_lock(&f->lock);
    f->signalled = true;
    f->result = r;
    pthread_cond_broadcast(&f->cond);
    pthread_mutex_unlock(&f->lock);
}

vitra_result vitra_fence_wait(vitra_fence *f, uint64_t timeout_ns)
{
    if (!f) return VITRA_ERROR_INVALID;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    if (timeout_ns != UINT64_MAX) {
        uint64_t ns = (uint64_t)until.tv_nsec + timeout_ns % 1000000000u;
        until.tv_sec += (time_t)(timeout_ns / 1000000000u + ns / 1000000000u);
        until.tv_nsec = (long)(ns % 1000000000u);
    }
    vitra_result r;
    pthread_mutex_lock(&f->lock);
    while (!f->signalled) {
        if (timeout_ns == UINT64_MAX) pthread_cond_wait(&f->cond, &f->lock);
        else if (pthread_cond_timedwait(&f->cond, &f->lock, &until) == ETIMEDOUT) break;
    }
    r = f->signalled ? f->result : VITRA_ERROR_TIMEOUT;
    pthread_mutex_unlock(&f->lock);
    return r;
}

int vitra_fence_signalled(vitra_fence *f)
{
    pthread_mutex_lock(&f->lock);
    int s = f->signalled;
    pthread_mutex_unlock(&f->lock);
    return s;
}

void vitra_fence_reset(vitra_fence *f)
{
    pthread_mutex_lock(&f->lock);
    f->signalled = false;
    f->result = VITRA_OK;
    pthread_mutex_unlock(&f->lock);
}

void vitra_fence_destroy(vitra_fence *f)
{
    if (!f) return;
    pthread_cond_destroy(&f->cond);
    pthread_mutex_destroy(&f->lock);
    free(f);
}

// ---- tiles ----

static uint32_t depth_word(vitra_format f, float depth, uint32_t stencil)
{
    if (f == VITRA_FORMAT_D24S8) {
        float d = depth < 0.0f ? 0.0f : depth > 1.0f ? 1.0f : depth;
        return (stencil & 0xffu) << 24 | (uint32_t)((double)d * 16777215.0 + 0.5);   // in float, 1.0 would round up to 2^24
    }
    uint32_t bits;
    memcpy(&bits, &depth, 4);
    return bits;
}

static void tile_rect(const vt_pass *p, uint32_t tile, vt_tile *t)
{
    int tx = (int)(tile % (uint32_t)p->tiles_x), ty = (int)(tile / (uint32_t)p->tiles_x);
    t->x0 = tx * VT_TILE;
    t->y0 = ty * VT_TILE;
    t->w = p->width - t->x0 < VT_TILE ? p->width - t->x0 : VT_TILE;
    t->h = p->height - t->y0 < VT_TILE ? p->height - t->y0 : VT_TILE;
}

// Copies between a target and the tile buffer, whose rows are VT_TILE pixels of `samples` words
static void tile_copy(const vt_pass *p, const vitra_texture *tex, vt_tile *t, uint32_t *buf, bool to_tile)
{
    int s = p->samples;
    size_t row = (size_t)t->w * s;
    for (int y = 0; y < t->h; y++) {
        uint32_t *texrow = (uint32_t *)tex->data + ((size_t)(t->y0 + y) * tex->width + t->x0) * s;
        uint32_t *tilerow = buf + (size_t)y * VT_TILE * s;
        if (to_tile) memcpy(tilerow, texrow, row * 4); else memcpy(texrow, tilerow, row * 4);
    }
}

static void tile_fill(vt_tile *t, uint32_t *buf, int samples, uint32_t word)
{
    for (int y = 0; y < t->h; y++) {
        uint32_t *r = buf + (size_t)y * VT_TILE * samples;
        for (int i = 0; i < t->w * samples; i++) r[i] = word;
    }
}

void vt_tile_load(vt_pass *p, uint32_t tile, vt_tile *t)
{
    tile_rect(p, tile, t);
    const vitra_pass_desc *d = &p->desc;
    if (d->color) {
        if (d->color_load == VITRA_LOAD_CLEAR) tile_fill(t, t->color, p->samples, vt_pack_color(d->color->format, d->clear_color));
        else if (d->color_load == VITRA_LOAD_KEEP) tile_copy(p, d->color, t, t->color, true);
        else tile_fill(t, t->color, p->samples, 0);
    }
    if (d->depth) {
        if (d->depth_load == VITRA_LOAD_CLEAR) tile_fill(t, t->depth, p->samples, depth_word(d->depth->format, d->clear_depth, d->clear_stencil));
        else if (d->depth_load == VITRA_LOAD_KEEP) tile_copy(p, d->depth, t, t->depth, true);
        else tile_fill(t, t->depth, p->samples, depth_word(d->depth->format, 1.0f, 0));
    }
}

// The average of 4 colour words, channel by channel (each byte is one channel in every format)
static uint32_t average4(const uint32_t *c)
{
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t s = ((c[0] >> sh) & 0xff) + ((c[1] >> sh) & 0xff) + ((c[2] >> sh) & 0xff) + ((c[3] >> sh) & 0xff);
        out |= ((s + 2) / 4) << sh;
    }
    return out;
}

void vt_tile_store(vt_pass *p, vt_tile *t)
{
    const vitra_pass_desc *d = &p->desc;
    if (d->color && d->color_store == VITRA_STORE_KEEP) tile_copy(p, d->color, t, t->color, false);
    if (d->color && d->resolve && p->samples == 4) {
        for (int y = 0; y < t->h; y++) {
            uint32_t *dst = (uint32_t *)d->resolve->data + (size_t)(t->y0 + y) * d->resolve->width + t->x0;
            const uint32_t *src = t->color + (size_t)y * VT_TILE * 4;
            for (int x = 0; x < t->w; x++) dst[x] = average4(src + x * 4);
        }
    }
    if (d->depth && d->depth_store == VITRA_STORE_KEEP) tile_copy(p, d->depth, t, t->depth, false);
}

static void tile_job(void *ctx, uint32_t tile, vt_worker *w)
{
    vt_pass *p = ctx;
    vt_tile_load(p, tile, &w->tile);
    if (p->bins[tile].count > 0) vt_raster_tile(p, tile, w);
    vt_tile_store(p, &w->tile);
}

// ---- passes ----

static bool target_ok(vitra_device *dev, const vitra_texture *t, uint32_t usage, const char *what)
{
    if (!t) return true;
    if (!(t->usage & usage) || t->format == VITRA_FORMAT_R8 || t->format == VITRA_FORMAT_RG8) {
        vt_warn(dev, "vitra_submit", "the pass's %s texture was not created for that use", what);
        return false;
    }
    return true;
}

static vitra_result pass_begin(vt_pass *p, vitra_device *dev, const vitra_pass_desc *d)
{
    memset(p, 0, sizeof(*p));
    p->dev = dev;
    p->desc = *d;
    const vitra_texture *any = d->color ? d->color : d->depth;
    p->width = any->width;
    p->height = any->height;
    p->samples = any->samples;
    if (!target_ok(dev, d->color, VITRA_TEXTURE_TARGET, "colour") || !target_ok(dev, d->depth, VITRA_TEXTURE_DEPTH, "depth"))
        return VITRA_ERROR_INVALID;
    if ((d->color && d->depth && (d->depth->width != p->width || d->depth->height != p->height || d->depth->samples != p->samples)) ||
        (d->resolve && (!d->color || p->samples != 4 || d->resolve->samples != 1 || d->resolve->width != p->width ||
                        d->resolve->height != p->height || d->resolve->format != d->color->format))) {
        vt_warn(dev, "vitra_submit", "the pass's targets differ in size, samples, or format");
        return VITRA_ERROR_INVALID;
    }
    p->tiles_x = (p->width + VT_TILE - 1) / VT_TILE;
    p->tiles_y = (p->height + VT_TILE - 1) / VT_TILE;
    p->bins = calloc((size_t)p->tiles_x * p->tiles_y, sizeof(vt_bin));
    return p->bins ? VITRA_OK : VITRA_ERROR_OUT_OF_MEMORY;
}

static void pass_free(vt_pass *p)
{
    if (p->bins) {
        for (int i = 0; i < p->tiles_x * p->tiles_y; i++) free(p->bins[i].tri);
    }
    free(p->bins);
    free(p->draws);
    vitra_device *dev = p->dev;
    for (uint32_t i = 0; i < p->nblocks; i++) {
        if (p->block_cap[i] == VT_BLOCK && dev->nfree_blocks < dev->cap_free_blocks) dev->free_blocks[dev->nfree_blocks++] = p->blocks[i];
        else free(p->blocks[i]);
    }
    free(p->blocks);
    free(p->block_cap);
    free(p->tri);
    memset(p, 0, sizeof(*p));
}

static double seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

#define VT_BIN_FLUSH_TRIS 32768u

static vitra_result pass_run(vt_pass *p)
{
    if (vt_virgl_can_run_pass(p->dev, p)) {
        double t0 = p->dev->stats ? seconds() : 0;
        vitra_result vr = vt_virgl_run_pass(p->dev, p);
        if (vr == VITRA_OK) {
            if (p->dev->stats) {
                fprintf(stderr, "vitra: pass %dx%d: %u draws (virgl gpu), %.2f ms\n",
                        p->width, p->height, p->ndraws, (seconds() - t0) * 1e3);
            }
            return VITRA_OK;
        }
        vt_warn(p->dev, "vitra_submit", "virgl pass failed (%s), falling back to software", vitra_result_name(vr));
    }
    double t0 = p->dev->stats ? seconds() : 0;
    double shade = 0, tile_time = 0;
    vitra_pass_desc orig_desc = p->desc;
    uint64_t total_tris = 0, total_binned = 0;
    uint32_t flushes = 0;

    for (uint32_t i = 0; i < p->ndraws && p->error == VITRA_OK; i++) {
        vt_vertex *verts = NULL;
        uint32_t *list = NULL, nlist = 0;
        double ts = p->dev->stats ? seconds() : 0;
        vitra_result r = vt_shade_vertices(p, &p->draws[i], &verts, &list, &nlist);
        if (p->dev->stats) shade += seconds() - ts;
        if (r == VITRA_OK && nlist > 0) vt_assemble(p, i, verts, list, nlist);
        else if (r != VITRA_OK) p->error = r;

        // Early bin flush for very large passes: bound memory kept in triangle blocks and bins.
        if (p->error == VITRA_OK && p->ntris >= VT_BIN_FLUSH_TRIS && i + 1 < p->ndraws) {
            double tf = p->dev->stats ? seconds() : 0;
            p->desc.color_store = VITRA_STORE_KEEP;
            p->desc.depth_store = VITRA_STORE_KEEP;
            p->desc.resolve = NULL;
            vt_pool_run(p->dev->pool, (uint32_t)(p->tiles_x * p->tiles_y), tile_job, p);
            if (p->dev->stats) {
                tile_time += seconds() - tf;
                total_tris += p->ntris;
                for (int k = 0; k < p->tiles_x * p->tiles_y; k++) total_binned += p->bins[k].count;
            }
            vt_bins_reset(p);
            vitra_device *dev = p->dev;
            for (uint32_t k = 0; k < p->nblocks; k++) {
                if (p->block_cap[k] == VT_BLOCK && dev->nfree_blocks < dev->cap_free_blocks)
                    dev->free_blocks[dev->nfree_blocks++] = p->blocks[k];
                else
                    free(p->blocks[k]);
            }
            p->nblocks = 0;
            p->ntris = 0;
            p->desc = orig_desc;
            p->desc.color_load = VITRA_LOAD_KEEP;
            p->desc.depth_load = VITRA_LOAD_KEEP;
            flushes++;
        }
    }
    if (p->error != VITRA_OK) return p->error;
    double t1 = p->dev->stats ? seconds() : 0;
    double fe_time = p->dev->stats ? (t1 - t0) - tile_time : 0;
    vt_pool_run(p->dev->pool, (uint32_t)(p->tiles_x * p->tiles_y), tile_job, p);
    if (p->desc.color) vt_virgl_tex_dirty(p->desc.color);
    if (p->desc.resolve) vt_virgl_tex_dirty(p->desc.resolve);
    if (p->dev->stats) {
        double t2 = seconds();
        tile_time += t2 - t1;
        total_tris += p->ntris;
        for (int i = 0; i < p->tiles_x * p->tiles_y; i++) total_binned += p->bins[i].count;
        fprintf(stderr, "vitra: pass %dx%d: %u draws, %llu triangles (%llu binned, %u flushes), front end %.2f ms (vertices %.2f), tiles %.2f ms\n",
                p->width, p->height, p->ndraws, (unsigned long long)total_tris, (unsigned long long)total_binned,
                flushes, fe_time * 1e3, shade * 1e3, tile_time * 1e3);
    }
    return p->error;
}

typedef struct {                // what later draws see: the state set so far in the list
    const vitra_pipeline *pipeline;
    vitra_bindings bindings;
    uint32_t uniform_size[VITRA_MAX_UNIFORM_SLOTS];
    const vitra_buffer *vb[VITRA_MAX_VERTEX_BUFFERS];
    size_t vb_offset[VITRA_MAX_VERTEX_BUFFERS];
    const vitra_buffer *ib;
    size_t ib_offset;
    vitra_index_type index_type;
    float viewport[6];
    int scissor[4];
    uint32_t stencil_ref;
} state;

static void state_for_pass(state *s, const vt_pass *p)
{
    s->viewport[0] = 0.0f; s->viewport[1] = 0.0f;
    s->viewport[2] = (float)p->width; s->viewport[3] = (float)p->height;
    s->viewport[4] = 0.0f; s->viewport[5] = 1.0f;
    s->scissor[0] = 0; s->scissor[1] = 0; s->scissor[2] = p->width; s->scissor[3] = p->height;
}

static vitra_result add_draw(vt_pass *p, const state *s, const vt_cmd_draw *c)
{
    if (!s->pipeline) { vt_warn(p->dev, "vitra_submit", "a draw without a pipeline"); return VITRA_ERROR_INVALID; }
    if (c->indexed && !s->ib) { vt_warn(p->dev, "vitra_submit", "an indexed draw without an index buffer"); return VITRA_ERROR_INVALID; }
    if (s->pipeline->d.samples != p->samples) { vt_warn(p->dev, "vitra_submit", "the pipeline's samples differ from the pass's"); return VITRA_ERROR_INVALID; }
    if (c->count == 0) return VITRA_OK;
    if (p->ndraws == p->cap_draws) {
        uint32_t cap = p->cap_draws ? p->cap_draws * 2 : 16;
        vt_draw *d = realloc(p->draws, cap * sizeof(*d));
        if (!d) return VITRA_ERROR_OUT_OF_MEMORY;
        p->draws = d;
        p->cap_draws = cap;
    }
    vt_draw *d = &p->draws[p->ndraws++];
    d->pipeline = s->pipeline;
    d->bindings = s->bindings;
    memcpy(d->uniform_size, s->uniform_size, sizeof(d->uniform_size));
    memcpy(d->vb, s->vb, sizeof(d->vb));
    memcpy(d->vb_offset, s->vb_offset, sizeof(d->vb_offset));
    d->ib = s->ib;
    d->ib_offset = s->ib_offset;
    d->index_type = s->index_type;
    memcpy(d->viewport, s->viewport, sizeof(d->viewport));
    memcpy(d->scissor, s->scissor, sizeof(d->scissor));
    d->stencil_ref = s->stencil_ref;
    d->call = *c;
    return VITRA_OK;
}

static vitra_result copy_texture(vitra_device *dev, const vt_cmd_copy_texture *c)
{
    const vitra_texture *s = c->src;
    vitra_texture *d = c->dst;
    if (!s || !d || s->format != d->format || s->width != d->width || s->height != d->height || s->samples != d->samples) {
        vt_warn(dev, "vitra_submit", "copy_texture needs textures of the same size and format");
        return VITRA_ERROR_INVALID;
    }
    size_t n = s->offset[s->levels < d->levels ? s->levels : d->levels];
    memcpy(d->data, s->data, n);
    return VITRA_OK;
}

static vitra_result run_list(vitra_device *dev, const vitra_cmdlist *l)
{
    if (l->error != VITRA_OK) return l->error;
    if (l->in_pass) { vt_warn(dev, "vitra_submit", "a list ends inside a pass"); return VITRA_ERROR_INVALID; }
    state s;
    memset(&s, 0, sizeof(s));
    vt_pass pass;
    memset(&pass, 0, sizeof(pass));
    bool in_pass = false;
    vitra_result r = VITRA_OK;
    for (size_t at = 0; at < l->used && r == VITRA_OK;) {
        const vt_cmd *c = (const vt_cmd *)(l->data + at);
        const void *body = c + 1;
        at += c->size;
        switch (c->op) {
        case VT_CMD_BEGIN_PASS:
            r = pass_begin(&pass, dev, &((const vt_cmd_begin_pass *)body)->pass);
            in_pass = true;
            state_for_pass(&s, &pass);
            break;
        case VT_CMD_END_PASS:
            r = pass_run(&pass);
            pass_free(&pass);
            in_pass = false;
            break;
        case VT_CMD_PIPELINE: s.pipeline = ((const vt_cmd_pipeline *)body)->p; break;
        case VT_CMD_VERTEX_BUFFER: {
            const vt_cmd_vertex_buffer *v = body;
            s.vb[v->slot] = v->b;
            s.vb_offset[v->slot] = v->offset;
            break;
        }
        case VT_CMD_INDEX_BUFFER: {
            const vt_cmd_index_buffer *v = body;
            s.ib = v->b;
            s.ib_offset = v->offset;
            s.index_type = v->type;
            break;
        }
        case VT_CMD_UNIFORMS: {
            const vt_cmd_uniforms *u = body;
            s.bindings.uniforms[u->slot] = u->size ? (const void *)(u + 1) : NULL;
            s.uniform_size[u->slot] = u->size;
            break;
        }
        case VT_CMD_TEXTURE: {
            const vt_cmd_texture *t = body;
            s.bindings.tex[t->slot] = t->t;
            s.bindings.smp[t->slot] = t->s;
            break;
        }
        case VT_CMD_VIEWPORT: {
            const vt_cmd_viewport *v = body;
            s.viewport[0] = v->x; s.viewport[1] = v->y; s.viewport[2] = v->w; s.viewport[3] = v->h;
            s.viewport[4] = v->zmin; s.viewport[5] = v->zmax;
            break;
        }
        case VT_CMD_SCISSOR: {
            const vt_cmd_scissor *v = body;
            int x0 = v->x < 0 ? 0 : v->x, y0 = v->y < 0 ? 0 : v->y;
            int x1 = v->x + v->w, y1 = v->y + v->h;
            if (in_pass) { if (x1 > pass.width) x1 = pass.width; if (y1 > pass.height) y1 = pass.height; }
            s.scissor[0] = x0; s.scissor[1] = y0; s.scissor[2] = x1 > x0 ? x1 : x0; s.scissor[3] = y1 > y0 ? y1 : y0;
            break;
        }
        case VT_CMD_STENCIL_REF: s.stencil_ref = ((const vt_cmd_stencil_ref *)body)->ref; break;
        case VT_CMD_DRAW: case VT_CMD_DRAW_INDEXED: r = add_draw(&pass, &s, body); break;
        case VT_CMD_COPY_TEXTURE: r = copy_texture(dev, body); break;
        default: r = VITRA_ERROR_INVALID; break;
        }
    }
    if (in_pass) pass_free(&pass);
    return r;
}

// Runs the lists with the device's run lock held, so that passes never overlap
static vitra_result run_lists(vitra_device *dev, vitra_cmdlist *const *lists, int n)
{
    vitra_result r = VITRA_OK;
    pthread_mutex_lock(&dev->run);
    for (int i = 0; i < n && r == VITRA_OK; i++) {
        if (!lists[i]) { r = VITRA_ERROR_INVALID; break; }
        r = run_list(dev, lists[i]);
    }
    pthread_mutex_unlock(&dev->run);
    return r;
}

static void *submitter(void *arg)
{
    vitra_device *dev = arg;
    pthread_mutex_lock(&dev->qlock);
    for (;;) {
        while (!dev->stop && !dev->queue) pthread_cond_wait(&dev->qcond, &dev->qlock);
        if (dev->stop && !dev->queue) break;
        struct vt_submission *s = dev->queue;
        dev->queue = s->next;
        if (!dev->queue) dev->queue_tail = NULL;
        dev->qbusy = true;
        pthread_mutex_unlock(&dev->qlock);
        fence_signal(s->fence, run_lists(dev, s->lists, s->n));
        free(s->lists);
        free(s);
        pthread_mutex_lock(&dev->qlock);
        dev->qbusy = false;
        if (!dev->queue) pthread_cond_broadcast(&dev->qidle);
    }
    pthread_mutex_unlock(&dev->qlock);
    return NULL;
}

// Waits for every queued submission to finish; vitra_device_destroy stops the thread
void vt_submitter_drain(vitra_device *dev, bool stop)
{
    pthread_mutex_lock(&dev->qlock);
    if (!dev->has_submitter) { pthread_mutex_unlock(&dev->qlock); return; }
    if (stop) {
        dev->stop = true;
        pthread_cond_broadcast(&dev->qcond);
        pthread_mutex_unlock(&dev->qlock);
        pthread_join(dev->submitter, NULL);
        dev->has_submitter = false;
        return;
    }
    while (dev->queue || dev->qbusy) pthread_cond_wait(&dev->qidle, &dev->qlock);
    pthread_mutex_unlock(&dev->qlock);
}

vitra_result vitra_submit(vitra_device *dev, vitra_cmdlist *const *lists, int n, vitra_fence *signal)
{
    if (!dev || n < 0 || (n > 0 && !lists)) return VITRA_ERROR_INVALID;
    if (!signal) {
        vt_submitter_drain(dev, false);
        return run_lists(dev, lists, n);
    }
    struct vt_submission *s = calloc(1, sizeof(*s));
    vitra_cmdlist **copy = n > 0 ? malloc((size_t)n * sizeof(*copy)) : NULL;
    if (!s || (n > 0 && !copy)) { free(s); free(copy); return VITRA_ERROR_OUT_OF_MEMORY; }
    for (int i = 0; i < n; i++) copy[i] = lists[i];
    s->lists = copy;
    s->n = n;
    s->fence = signal;
    vitra_fence_reset(signal);
    pthread_mutex_lock(&dev->qlock);
    if (!dev->has_submitter) {
        if (pthread_create(&dev->submitter, NULL, submitter, dev) != 0) {
            pthread_mutex_unlock(&dev->qlock);
            free(s->lists);
            free(s);
            vitra_result r = run_lists(dev, lists, n);     // no thread: run it here
            fence_signal(signal, r);
            return r;
        }
        dev->has_submitter = true;
    }
    if (dev->queue_tail) dev->queue_tail->next = s; else dev->queue = s;
    dev->queue_tail = s;
    pthread_cond_signal(&dev->qcond);
    pthread_mutex_unlock(&dev->qlock);
    return VITRA_OK;
}
