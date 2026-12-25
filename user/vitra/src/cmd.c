// cmd.c - command lists: each call appends a record (vt_cmd header and payload) to a byte array.
// Recording checks only what it can see; the queue checks the rest when it runs the list.
#include "internal.h"

#include <stdlib.h>
#include <string.h>

vitra_result vitra_cmdlist_create(vitra_device *dev, vitra_cmdlist **out)
{
    if (!dev || !out) return VITRA_ERROR_INVALID;
    vitra_cmdlist *l = calloc(1, sizeof(*l));
    if (!l) return VITRA_ERROR_OUT_OF_MEMORY;
    l->dev = dev;
    *out = l;
    return VITRA_OK;
}

void vitra_cmdlist_destroy(vitra_cmdlist *l)
{
    if (!l) return;
    free(l->data);
    free(l);
}

void vitra_cmd_reset(vitra_cmdlist *l)
{
    l->used = 0;
    l->error = VITRA_OK;
    l->in_pass = false;
}

static void fail(vitra_cmdlist *l, const char *call, const char *why)
{
    vt_warn(l->dev, call, "%s", why);
    if (l->error == VITRA_OK) l->error = VITRA_ERROR_INVALID;
}

// Reserves a record of `payload` bytes (plus `extra` bytes after it) and returns its payload
static void *put(vitra_cmdlist *l, uint32_t op, size_t payload, size_t extra)
{
    size_t size = (sizeof(vt_cmd) + payload + extra + 7) & ~(size_t)7;
    if (l->used + size > l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 4096;
        while (cap < l->used + size) cap *= 2;
        uint8_t *d = realloc(l->data, cap);
        if (!d) { l->error = VITRA_ERROR_OUT_OF_MEMORY; return NULL; }
        l->data = d;
        l->cap = cap;
    }
    vt_cmd *c = (vt_cmd *)(l->data + l->used);
    c->op = op;
    c->size = (uint32_t)size;
    l->used += size;
    void *p = c + 1;
    memset(p, 0, payload + extra);
    return p;
}

void vitra_cmd_begin_pass(vitra_cmdlist *l, const vitra_pass_desc *pass)
{
    if (l->in_pass) { fail(l, "vitra_cmd_begin_pass", "a pass is already open"); return; }
    if (!pass || (!pass->color && !pass->depth)) { fail(l, "vitra_cmd_begin_pass", "a pass needs a colour or depth target"); return; }
    vt_cmd_begin_pass *c = put(l, VT_CMD_BEGIN_PASS, sizeof(*c), 0);
    if (!c) return;
    memcpy(&c->pass, pass, pass->struct_size && pass->struct_size < sizeof(c->pass) ? pass->struct_size : sizeof(c->pass));
    l->in_pass = true;
}

void vitra_cmd_end_pass(vitra_cmdlist *l)
{
    if (!l->in_pass) { fail(l, "vitra_cmd_end_pass", "no pass is open"); return; }
    put(l, VT_CMD_END_PASS, 0, 0);
    l->in_pass = false;
}

void vitra_cmd_set_pipeline(vitra_cmdlist *l, vitra_pipeline *p)
{
    vt_cmd_pipeline *c = put(l, VT_CMD_PIPELINE, sizeof(*c), 0);
    if (c) c->p = p;
}

void vitra_cmd_set_vertex_buffer(vitra_cmdlist *l, int slot, vitra_buffer *b, size_t offset)
{
    if (slot < 0 || slot >= VITRA_MAX_VERTEX_BUFFERS) { fail(l, "vitra_cmd_set_vertex_buffer", "bad slot"); return; }
    vt_cmd_vertex_buffer *c = put(l, VT_CMD_VERTEX_BUFFER, sizeof(*c), 0);
    if (c) { c->slot = slot; c->b = b; c->offset = offset; }
}

void vitra_cmd_set_index_buffer(vitra_cmdlist *l, vitra_buffer *b, size_t offset, vitra_index_type type)
{
    vt_cmd_index_buffer *c = put(l, VT_CMD_INDEX_BUFFER, sizeof(*c), 0);
    if (c) { c->b = b; c->offset = offset; c->type = type; }
}

void vitra_cmd_set_uniforms(vitra_cmdlist *l, int slot, const void *data, size_t size)
{
    if (slot < 0 || slot >= VITRA_MAX_UNIFORM_SLOTS || size > VITRA_MAX_UNIFORM_SIZE || (size && !data)) {
        fail(l, "vitra_cmd_set_uniforms", "bad slot or size");
        return;
    }
    vt_cmd_uniforms *c = put(l, VT_CMD_UNIFORMS, sizeof(*c), size);
    if (!c) return;
    c->slot = slot;
    c->size = (uint32_t)size;
    if (size) memcpy(c + 1, data, size);
}

void vitra_cmd_set_texture(vitra_cmdlist *l, int slot, vitra_texture *t, vitra_sampler *s)
{
    if (slot < 0 || slot >= VITRA_MAX_TEXTURES) { fail(l, "vitra_cmd_set_texture", "bad slot"); return; }
    vt_cmd_texture *c = put(l, VT_CMD_TEXTURE, sizeof(*c), 0);
    if (c) { c->slot = slot; c->t = t; c->s = s; }
}

void vitra_cmd_set_viewport(vitra_cmdlist *l, float x, float y, float w, float h, float zmin, float zmax)
{
    vt_cmd_viewport *c = put(l, VT_CMD_VIEWPORT, sizeof(*c), 0);
    if (c) { c->x = x; c->y = y; c->w = w; c->h = h; c->zmin = zmin; c->zmax = zmax; }
}

void vitra_cmd_set_scissor(vitra_cmdlist *l, int x, int y, int w, int h)
{
    vt_cmd_scissor *c = put(l, VT_CMD_SCISSOR, sizeof(*c), 0);
    if (c) { c->x = x; c->y = y; c->w = w; c->h = h; }
}

void vitra_cmd_set_stencil_ref(vitra_cmdlist *l, uint32_t ref)
{
    vt_cmd_stencil_ref *c = put(l, VT_CMD_STENCIL_REF, sizeof(*c), 0);
    if (c) c->ref = ref;
}

static void draw(vitra_cmdlist *l, const char *call, bool indexed, uint32_t count, uint32_t instances,
                 uint32_t first, int32_t base, uint32_t first_instance)
{
    if (!l->in_pass) { fail(l, call, "draws go inside a pass"); return; }
    vt_cmd_draw *c = put(l, indexed ? VT_CMD_DRAW_INDEXED : VT_CMD_DRAW, sizeof(*c), 0);
    if (!c) return;
    c->count = count;
    c->instances = instances ? instances : 1;
    c->first = first;
    c->base_vertex = base;
    c->first_instance = first_instance;
    c->indexed = indexed;
}

void vitra_cmd_draw(vitra_cmdlist *l, uint32_t vertices, uint32_t instances, uint32_t first, uint32_t first_instance)
{
    draw(l, "vitra_cmd_draw", false, vertices, instances, first, 0, first_instance);
}

void vitra_cmd_draw_indexed(vitra_cmdlist *l, uint32_t indices, uint32_t instances, uint32_t first,
                            int32_t base_vertex, uint32_t first_instance)
{
    draw(l, "vitra_cmd_draw_indexed", true, indices, instances, first, base_vertex, first_instance);
}

void vitra_cmd_copy_texture(vitra_cmdlist *l, vitra_texture *src, vitra_texture *dst)
{
    if (l->in_pass) { fail(l, "vitra_cmd_copy_texture", "copies go outside passes"); return; }
    vt_cmd_copy_texture *c = put(l, VT_CMD_COPY_TEXTURE, sizeof(*c), 0);
    if (c) { c->src = src; c->dst = dst; }
}
