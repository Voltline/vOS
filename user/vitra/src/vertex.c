// vertex.c - vertex fetch and the vertex shader. Attributes are read from the vertex buffers,
// converted to floats, and passed to the shader. An indexed draw shades each vertex once when
// its indices span a small range (the common case), else once per index.
#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const vt_draw *d;
    const vitra_pipeline *p;
    vt_pass *pass;
} fetch;

// Reads attribute `i` of vertex `vertex`/instance `instance` into out[0..3]; false if out of range
static bool read_attr(const fetch *f, uint32_t i, uint32_t vertex, uint32_t instance, float out[4])
{
    const vitra_attribute *a = &f->p->d.attributes[i];
    const vitra_buffer *b = f->d->vb[a->buffer];
    const vitra_vertex_buffer_layout *l = &f->p->d.buffers[a->buffer];
    static const uint32_t bytes[] = {0, 4, 8, 12, 16, 4, 4};
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (!b) return false;
    size_t at = f->d->vb_offset[a->buffer] + (size_t)(l->per_instance ? instance : vertex) * l->stride + a->offset;
    if (at + bytes[a->format] > b->size || at + bytes[a->format] < at) return false;
    const uint8_t *src = b->data + at;
    switch (a->format) {
    case VITRA_ATTR_FLOAT1: case VITRA_ATTR_FLOAT2: case VITRA_ATTR_FLOAT3: case VITRA_ATTR_FLOAT4:
        memcpy(out, src, bytes[a->format]);
        break;
    case VITRA_ATTR_UNORM8X4:
        for (int c = 0; c < 4; c++) out[c] = src[c] / 255.0f;
        break;
    case VITRA_ATTR_UINT16X2: {
        uint16_t v[2];
        memcpy(v, src, 4);
        out[0] = v[0];
        out[1] = v[1];
        break;
    }
    default: break;
    }
    return true;
}

static bool shade(const fetch *f, uint32_t vertex, uint32_t instance, vt_vertex *out)
{
    float attr[VITRA_MAX_ATTRIBUTES][4];
    const float *ptr[VITRA_MAX_ATTRIBUTES];
    bool ok = true;
    for (uint32_t i = 0; i < f->p->nattributes; i++) {
        ok &= read_attr(f, i, vertex, instance, attr[i]);
        ptr[i] = attr[i];
    }
    memset(out, 0, sizeof(*out));
    out->pos[3] = 1.0f;
    f->p->d.vertex_fn(f->p->d.user, &f->d->bindings, ptr, vertex, instance, out->pos, out->var);
    return ok;
}

static uint32_t index_at(const vt_draw *d, uint32_t i)
{
    const uint8_t *base = d->ib->data + d->ib_offset;
    if (d->index_type == VITRA_INDEX_U16) {
        uint16_t v;
        memcpy(&v, base + (size_t)i * 2, 2);
        return v;
    }
    uint32_t v;
    memcpy(&v, base + (size_t)i * 4, 4);
    return v;
}

// Vertex shading runs on all workers, CHUNK vertices per job; each vertex is independent, so
// the results do not depend on how the jobs are spread
#define CHUNK 128

typedef struct {
    const fetch *f;
    vt_vertex *out;
    uint32_t span, lo;
    bool ranged;
    uint64_t total;             // span * instances
    _Atomic bool bad;
} shade_job;

static void shade_chunk(void *ctx, uint32_t job, vt_worker *w)
{
    (void)w;
    shade_job *j = ctx;
    const vt_draw *d = j->f->d;
    uint64_t end = (uint64_t)(job + 1) * CHUNK < j->total ? (uint64_t)(job + 1) * CHUNK : j->total;
    bool ok = true;
    for (uint64_t s = (uint64_t)job * CHUNK; s < end; s++) {
        uint32_t k = (uint32_t)(s / j->span), i = (uint32_t)(s % j->span);
        uint32_t vertex = j->ranged ? j->lo + i : (uint32_t)((int64_t)index_at(d, d->call.first + i) + d->call.base_vertex);
        ok &= shade(j->f, vertex, d->call.first_instance + k, &j->out[s]);
    }
    if (!ok) atomic_store(&j->bad, true);
}

vitra_result vt_shade_vertices(vt_pass *pass, const vt_draw *d, vt_vertex **out, uint32_t **list, uint32_t *nlist)
{
    *out = NULL;
    *list = NULL;
    *nlist = 0;
    fetch f = {d, d->pipeline, pass};
    const vt_cmd_draw *c = &d->call;
    uint32_t n = c->count, inst = c->instances;
    if ((uint64_t)n * inst > 64u * 1024 * 1024) return VITRA_ERROR_INVALID;
    if (c->indexed) {
        size_t isz = d->index_type == VITRA_INDEX_U16 ? 2 : 4;
        if (d->ib_offset + ((size_t)c->first + n) * isz > d->ib->size) {
            vt_warn(pass->dev, "vitra_submit", "indices %u..%u lie outside the index buffer", c->first, c->first + n);
            return VITRA_ERROR_INVALID;
        }
    }
    // The vertices one instance uses: [lo, lo + span) for a range, or one per index
    uint32_t lo = c->first, span = n;
    bool ranged = true;
    if (c->indexed) {
        int64_t mn = INT64_MAX, mx = INT64_MIN;
        for (uint32_t i = 0; i < n; i++) {
            int64_t v = (int64_t)index_at(d, c->first + i) + c->base_vertex;
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        if (mn < 0) { vt_warn(pass->dev, "vitra_submit", "base_vertex makes an index negative"); return VITRA_ERROR_INVALID; }
        lo = (uint32_t)mn;
        span = (uint32_t)(mx - mn + 1);
        if (span > 2 * n + 64) { ranged = false; span = n; }
    }
    vitra_device *dev = pass->dev;
    size_t vsize = (size_t)span * inst * sizeof(vt_vertex), lsize = (size_t)n * inst * sizeof(uint32_t);
    if (vsize > dev->vcache_size) {
        void *p = realloc(dev->vcache, vsize);
        if (!p) return VITRA_ERROR_OUT_OF_MEMORY;
        dev->vcache = p;
        dev->vcache_size = vsize;
    }
    if (lsize > dev->lcache_size) {
        void *p = realloc(dev->lcache, lsize);
        if (!p) return VITRA_ERROR_OUT_OF_MEMORY;
        dev->lcache = p;
        dev->lcache_size = lsize;
    }
    vt_vertex *v = dev->vcache;
    uint32_t *l = dev->lcache;
    shade_job job = {&f, v, span, lo, ranged, (uint64_t)span * inst, false};
    uint32_t chunks = (uint32_t)((job.total + CHUNK - 1) / CHUNK);
    vt_pool_run(pass->dev->pool, chunks, shade_chunk, &job);
    bool ok = !atomic_load(&job.bad);
    for (uint32_t k = 0; k < inst; k++) {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t at = i;
            if (c->indexed && ranged) at = (uint32_t)((int64_t)index_at(d, c->first + i) + c->base_vertex) - lo;
            l[(size_t)k * n + i] = (uint32_t)((size_t)k * span + at);
        }
    }
    if (!ok) vt_warn(pass->dev, "vitra_submit", "a draw read attributes outside its vertex buffers (they read as 0, 0, 0, 1)");
    *out = v;
    *list = l;
    *nlist = n * inst;
    // Each instance is its own run of triangles; vt_assemble gets them one instance at a time
    // through the draw's count, so strips do not join across instances
    return VITRA_OK;
}
