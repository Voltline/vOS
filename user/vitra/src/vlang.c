// vlang.c - the C side of vitra.vl. vLang cannot lay out structs with function pointers, so the
// pipeline and pass descriptions are filled through calls with plain arguments here; and vLang
// shaders are function values (closure objects), so trampolines call them as the vLang ABI says:
// the object's first payload word is the code address, called with the object first.
#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef void (*vl_vertex_code)(void *self, const vitra_bindings *b, const float *const *attrs, uint32_t vi,
                               uint32_t ii, float *pos, float *var);
typedef void (*vl_fragment_code)(void *self, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out);

typedef struct {
    vitra_pipeline_desc d;
    void *vs, *fs;              // vLang function values; vitra.vl keeps them alive with the pipeline
} vl_builder;

static void vl_vertex(void *user, const vitra_bindings *b, const float *const *attrs, uint32_t vi, uint32_t ii,
                      float *pos, float *var)
{
    vl_builder *s = user;
    (*(vl_vertex_code *)s->vs)(s->vs, b, attrs, vi, ii, pos, var);
}

static void vl_fragment(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    vl_builder *s = user;
    (*(vl_fragment_code *)s->fs)(s->fs, b, q, out);
}

void *vitra_vl_pipeline_new(void *vs, void *fs, uint32_t nvaryings, uint32_t flags)
{
    vl_builder *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->d.struct_size = sizeof(s->d);
    s->d.vertex_fn = vl_vertex;
    s->d.fragment_fn = vl_fragment;
    s->d.user = s;
    s->d.nvaryings = nvaryings;
    s->d.flags = flags;
    s->vs = vs;
    s->fs = fs;
    return s;
}

void vitra_vl_pipeline_attribute(void *p, uint32_t i, int32_t format, uint32_t buffer, uint32_t offset)
{
    vl_builder *s = p;
    if (i < VITRA_MAX_ATTRIBUTES) s->d.attributes[i] = (vitra_attribute){(vitra_attr_format)format, buffer, offset};
}

void vitra_vl_pipeline_buffer(void *p, uint32_t slot, uint32_t stride, uint32_t per_instance)
{
    vl_builder *s = p;
    if (slot < VITRA_MAX_VERTEX_BUFFERS) s->d.buffers[slot] = (vitra_vertex_buffer_layout){stride, per_instance};
}

void vitra_vl_pipeline_raster(void *p, int32_t topology, int32_t cull, int32_t front_face)
{
    vl_builder *s = p;
    s->d.topology = (vitra_topology)topology;
    s->d.cull = (vitra_cull)cull;
    s->d.front_face = (vitra_front_face)front_face;
}

void vitra_vl_pipeline_depth(void *p, uint32_t test, uint32_t write, int32_t compare)
{
    vl_builder *s = p;
    s->d.depth_test = test;
    s->d.depth_write = write;
    s->d.depth_compare = (vitra_compare)compare;
}

void vitra_vl_pipeline_blend(void *p, uint32_t on, int32_t src_color, int32_t dst_color, int32_t src_alpha,
                             int32_t dst_alpha, int32_t color_op, int32_t alpha_op)
{
    vl_builder *s = p;
    s->d.blend = on;
    s->d.src_color = (vitra_blend_factor)src_color;
    s->d.dst_color = (vitra_blend_factor)dst_color;
    s->d.src_alpha = (vitra_blend_factor)src_alpha;
    s->d.dst_alpha = (vitra_blend_factor)dst_alpha;
    s->d.color_op = (vitra_blend_op)color_op;
    s->d.alpha_op = (vitra_blend_op)alpha_op;
}

void vitra_vl_pipeline_samples(void *p, int32_t samples, uint32_t write_mask)
{
    vl_builder *s = p;
    s->d.samples = samples;
    s->d.write_mask = write_mask;
}

// Creates the pipeline; the builder stays allocated (the pipeline's shaders use it) until
// vitra_vl_pipeline_free, after vitra_pipeline_destroy
vitra_result vitra_vl_pipeline_build(vitra_device *dev, void *p, vitra_pipeline **out)
{
    return vitra_pipeline_create(dev, &((vl_builder *)p)->d, out);
}

void vitra_vl_pipeline_free(void *p) { free(p); }

vitra_result vitra_vl_texture(vitra_device *dev, int32_t format, int32_t w, int32_t h, int32_t levels, int32_t samples,
                              uint32_t usage, vitra_texture **out)
{
    vitra_texture_desc d = {sizeof(d), (vitra_format)format, w, h, levels, samples, usage};
    return vitra_texture_create(dev, &d, out);
}

vitra_result vitra_vl_buffer(vitra_device *dev, uint64_t size, uint32_t usage, const void *data, vitra_buffer **out)
{
    vitra_buffer_desc d = {sizeof(d), (size_t)size, usage};
    return vitra_buffer_create(dev, &d, data, out);
}

vitra_result vitra_vl_sampler(vitra_device *dev, int32_t mag, int32_t min, int32_t mip, int32_t address, vitra_sampler **out)
{
    vitra_sampler_desc d;
    memset(&d, 0, sizeof(d));
    d.struct_size = sizeof(d);
    d.mag = (vitra_filter)mag;
    d.min = (vitra_filter)min;
    d.mip = (vitra_filter)mip;
    d.u = d.v = (vitra_address)address;
    return vitra_sampler_create(dev, &d, out);
}

void vitra_vl_begin_pass_msaa(vitra_cmdlist *l, vitra_texture *color, vitra_texture *resolve,
                              int32_t color_load, float r, float g, float b, float a,
                              vitra_texture *depth, int32_t depth_load, float clear_depth)
{
    vitra_pass_desc p;
    memset(&p, 0, sizeof(p));
    p.struct_size = sizeof(p);
    p.color = color;
    p.color_load = (vitra_load)color_load;
    p.color_store = resolve ? VITRA_STORE_DONT_CARE : VITRA_STORE_KEEP;
    p.resolve = resolve;
    p.clear_color[0] = r;
    p.clear_color[1] = g;
    p.clear_color[2] = b;
    p.clear_color[3] = a;
    p.depth = depth;
    p.depth_load = (vitra_load)depth_load;
    p.depth_store = VITRA_STORE_DONT_CARE;
    p.clear_depth = clear_depth;
    vitra_cmd_begin_pass(l, &p);
}

void vitra_vl_begin_pass(vitra_cmdlist *l, vitra_texture *color, int32_t color_load, float r, float g, float b, float a,
                         vitra_texture *depth, int32_t depth_load, float clear_depth)
{
    vitra_vl_begin_pass_msaa(l, color, NULL, color_load, r, g, b, a, depth, depth_load, clear_depth);
}

vitra_result vitra_vl_submit(vitra_device *dev, vitra_cmdlist *l) { return vitra_submit(dev, &l, 1, NULL); }

const char *vitra_vl_renderer(vitra_device *dev)
{
    vitra_info_out info;
    vitra_info(dev, &info);
    return info.renderer;
}

const void *vitra_vl_uniform(const vitra_bindings *b, int32_t slot)
{
    return slot >= 0 && slot < VITRA_MAX_UNIFORM_SLOTS ? b->uniforms[slot] : NULL;
}
