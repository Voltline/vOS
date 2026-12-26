// resource.c - buffers, textures, and samplers: creation, uploads, reads, and mip chains
#include "internal.h"

#include <stdlib.h>
#include <string.h>

uint32_t vt_format_bpp(vitra_format f)
{
    switch (f) {
    case VITRA_FORMAT_BGRA8: case VITRA_FORMAT_RGBA8: case VITRA_FORMAT_D32F: case VITRA_FORMAT_D24S8: return 4;
    case VITRA_FORMAT_RG8: return 2;
    case VITRA_FORMAT_R8: return 1;
    default: return 0;
    }
}

bool vt_format_is_depth(vitra_format f) { return f == VITRA_FORMAT_D32F || f == VITRA_FORMAT_D24S8; }

static uint32_t unorm8(float v)
{
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (uint32_t)(v * 255.0f + 0.5f);
}

uint32_t vt_pack_color(vitra_format f, const float c[4])
{
    uint32_t r = unorm8(c[0]), g = unorm8(c[1]), b = unorm8(c[2]), a = unorm8(c[3]);
    switch (f) {
    case VITRA_FORMAT_BGRA8: return a << 24 | r << 16 | g << 8 | b;
    case VITRA_FORMAT_RGBA8: return a << 24 | b << 16 | g << 8 | r;   // bytes R G B A, little-endian
    case VITRA_FORMAT_RG8: return g << 8 | r;
    case VITRA_FORMAT_R8: return r;
    default: return 0;
    }
}

// ---- buffers ----

vitra_result vitra_buffer_create(vitra_device *dev, const vitra_buffer_desc *d, const void *data, vitra_buffer **out)
{
    if (!dev || !d || !out || d->size == 0) return VITRA_ERROR_INVALID;
    vitra_buffer *b = calloc(1, sizeof(*b));
    if (!b) return VITRA_ERROR_OUT_OF_MEMORY;
    b->data = calloc(1, d->size);
    if (!b->data) { free(b); return VITRA_ERROR_OUT_OF_MEMORY; }
    b->dev = dev;
    b->size = d->size;
    b->usage = d->usage;
    if (data) memcpy(b->data, data, d->size);
    *out = b;
    return VITRA_OK;
}

vitra_result vitra_buffer_write(vitra_buffer *b, size_t offset, const void *data, size_t size)
{
    if (!b || !data || offset > b->size || size > b->size - offset) {
        vt_warn(b ? b->dev : NULL, "vitra_buffer_write", "write outside the buffer");
        return VITRA_ERROR_INVALID;
    }
    memcpy(b->data + offset, data, size);
    vt_virgl_buf_dirty(b);
    return VITRA_OK;
}

void vitra_buffer_destroy(vitra_buffer *b)
{
    if (!b) return;
    vt_virgl_buf_destroy(b);
    free(b->data);
    free(b);
}

// ---- textures ----

static void layout_levels(vitra_texture *t)
{
    size_t off = 0;
    int w = t->width, h = t->height;
    for (int i = 0; i < t->levels; i++) {
        t->offset[i] = off;
        t->lw[i] = w;
        t->lh[i] = h;
        off += (size_t)w * h * t->bpp * (i == 0 ? t->samples : 1);
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    t->offset[t->levels] = off;
}

static int full_chain(int w, int h)
{
    int n = 1;
    while ((w > 1 || h > 1) && n < 15) { w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; n++; }
    return n;
}

vitra_result vitra_texture_create(vitra_device *dev, const vitra_texture_desc *d, vitra_texture **out)
{
    if (!dev || !d || !out) return VITRA_ERROR_INVALID;
    *out = NULL;
    uint32_t bpp = vt_format_bpp(d->format);
    int samples = d->samples ? d->samples : 1;
    if (!bpp || d->width < 1 || d->height < 1 || d->width > VITRA_MAX_TARGET_SIZE || d->height > VITRA_MAX_TARGET_SIZE ||
        (samples != 1 && samples != 4)) {
        vt_warn(dev, "vitra_texture_create", "bad format, size, or sample count");
        return VITRA_ERROR_INVALID;
    }
    int levels = d->levels > 0 ? d->levels : full_chain(d->width, d->height);
    if (levels > full_chain(d->width, d->height)) levels = full_chain(d->width, d->height);
    if (samples > 1 && levels > 1) { vt_warn(dev, "vitra_texture_create", "MSAA textures have one level"); return VITRA_ERROR_INVALID; }
    if ((d->usage & VITRA_TEXTURE_DEPTH) && !vt_format_is_depth(d->format)) return VITRA_ERROR_INVALID;
    vitra_texture *t = calloc(1, sizeof(*t));
    if (!t) return VITRA_ERROR_OUT_OF_MEMORY;
    t->dev = dev;
    t->format = d->format;
    t->width = d->width;
    t->height = d->height;
    t->levels = levels;
    t->samples = samples;
    t->usage = d->usage;
    t->bpp = bpp;
    layout_levels(t);
    t->data = calloc(1, t->offset[levels]);
    if (!t->data) { free(t); return VITRA_ERROR_OUT_OF_MEMORY; }
    *out = t;
    return VITRA_OK;
}

void vt_texture_wrap(vitra_texture *t, vitra_device *dev, vitra_format f, int w, int h, void *data)
{
    memset(t, 0, sizeof(*t));
    t->dev = dev;
    t->format = f;
    t->width = w;
    t->height = h;
    t->levels = 1;
    t->samples = 1;
    t->usage = VITRA_TEXTURE_TARGET | VITRA_TEXTURE_SAMPLED;
    t->bpp = vt_format_bpp(f);
    layout_levels(t);
    t->data = data;
    t->external = true;
}

vitra_result vitra_texture_create_external(vitra_device *dev, vitra_format format, int width, int height,
                                           void *pixels, vitra_texture **out)
{
    if (!dev || !out || !pixels || vt_format_is_depth(format) || !vt_format_bpp(format) || width < 1 || height < 1 ||
        width > VITRA_MAX_TARGET_SIZE || height > VITRA_MAX_TARGET_SIZE) {
        vt_warn(dev, "vitra_texture_create_external", "bad format, size, or memory");
        return VITRA_ERROR_INVALID;
    }
    vitra_texture *t = malloc(sizeof(*t));
    if (!t) return VITRA_ERROR_OUT_OF_MEMORY;
    vt_texture_wrap(t, dev, format, width, height, pixels);
    *out = t;
    return VITRA_OK;
}

static vitra_result copy_rect(vitra_texture *t, int level, int x, int y, int w, int h, void *px, size_t stride, bool write)
{
    if (!t || !px || level < 0 || level >= t->levels || x < 0 || y < 0 || w < 0 || h < 0 ||
        x + w > t->lw[level] || y + h > t->lh[level]) return VITRA_ERROR_INVALID;
    if (t->samples > 1) return VITRA_ERROR_INVALID;
    size_t row = (size_t)w * t->bpp;
    if (stride == 0) stride = row;
    uint8_t *base = t->data + t->offset[level];
    for (int j = 0; j < h; j++) {
        uint8_t *tex = base + ((size_t)(y + j) * t->lw[level] + x) * t->bpp;
        uint8_t *mem = (uint8_t *)px + (size_t)j * stride;
        if (write) memcpy(tex, mem, row); else memcpy(mem, tex, row);
    }
    return VITRA_OK;
}

vitra_result vitra_texture_write(vitra_texture *t, int level, int x, int y, int w, int h, const void *px, size_t stride)
{
    vitra_result r = copy_rect(t, level, x, y, w, h, (void *)px, stride, true);
    if (r == VITRA_OK) {
        if (level == 0 && t->levels == 1) vt_virgl_tex_dirty_rect(t, x, y, w, h);
        else vt_virgl_tex_dirty(t);
    }
    if (r != VITRA_OK) vt_warn(t ? t->dev : NULL, "vitra_texture_write", "rectangle outside the level, or an MSAA texture");
    return r;
}

vitra_result vitra_texture_read(vitra_texture *t, int level, int x, int y, int w, int h, void *px, size_t stride)
{
    if (t && (t->usage & VITRA_TEXTURE_GPU_ONLY) && t->dev && t->dev->gpu) return VITRA_ERROR_UNSUPPORTED;
    vitra_result r = copy_rect(t, level, x, y, w, h, px, stride, false);
    if (r != VITRA_OK) vt_warn(t ? t->dev : NULL, "vitra_texture_read", "rectangle outside the level, or an MSAA texture");
    return r;
}

vitra_result vitra_texture_touch(vitra_texture *t, int x, int y, int w, int h)
{
    if (!t || x < 0 || y < 0 || w < 0 || h < 0 || x + w > t->width || y + h > t->height) return VITRA_ERROR_INVALID;
    if (w == 0 || h == 0) return VITRA_OK;
    if (t->levels == 1) vt_virgl_tex_dirty_rect(t, x, y, w, h);
    else vt_virgl_tex_dirty(t);
    return VITRA_OK;
}

vitra_result vitra_texture_scanout(vitra_device *dev, vitra_texture *t)
{
    if (!dev) return VITRA_ERROR_INVALID;
    if (t && (!(t->usage & VITRA_TEXTURE_SCANOUT) || t->samples != 1 || t->dev != dev)) return VITRA_ERROR_INVALID;
    return vt_virgl_scanout(dev, t);
}

vitra_result vitra_texture_flush(vitra_texture *t, int x, int y, int w, int h)
{
    if (!t) return VITRA_ERROR_INVALID;
    return vt_virgl_flush(t, x, y, w, h);
}

// Each texel of level i+1 is the average of up to 2x2 texels of level i, channel by channel
vitra_result vitra_texture_generate_mips(vitra_texture *t)
{
    if (!t || t->samples > 1 || vt_format_is_depth(t->format)) return VITRA_ERROR_INVALID;
    uint32_t bpp = t->bpp;
    for (int i = 1; i < t->levels; i++) {
        const uint8_t *src = t->data + t->offset[i - 1];
        uint8_t *dst = t->data + t->offset[i];
        int sw = t->lw[i - 1], sh = t->lh[i - 1], dw = t->lw[i], dh = t->lh[i];
        for (int y = 0; y < dh; y++) {
            for (int x = 0; x < dw; x++) {
                int x0 = x * 2, y0 = y * 2;
                int x1 = x0 + 1 < sw ? x0 + 1 : x0, y1 = y0 + 1 < sh ? y0 + 1 : y0;
                for (uint32_t c = 0; c < bpp; c++) {
                    uint32_t s = src[((size_t)y0 * sw + x0) * bpp + c] + src[((size_t)y0 * sw + x1) * bpp + c] +
                                 src[((size_t)y1 * sw + x0) * bpp + c] + src[((size_t)y1 * sw + x1) * bpp + c];
                    dst[((size_t)y * dw + x) * bpp + c] = (uint8_t)((s + 2) / 4);
                }
            }
        }
    }
    vt_virgl_tex_dirty(t);
    return VITRA_OK;
}

void vitra_texture_size(const vitra_texture *t, int *width, int *height)
{
    if (width) *width = t ? t->width : 0;
    if (height) *height = t ? t->height : 0;
}

vitra_format vitra_texture_format(const vitra_texture *t) { return t ? t->format : VITRA_FORMAT_NONE; }

void vitra_texture_destroy(vitra_texture *t)
{
    if (!t) return;
    vt_virgl_tex_destroy(t);
    if (!t->external) free(t->data);
    free(t);
}

// ---- samplers ----

vitra_result vitra_sampler_create(vitra_device *dev, const vitra_sampler_desc *d, vitra_sampler **out)
{
    if (!dev || !out) return VITRA_ERROR_INVALID;
    vitra_sampler *s = calloc(1, sizeof(*s));
    if (!s) return VITRA_ERROR_OUT_OF_MEMORY;
    if (d) memcpy(&s->d, d, d->struct_size && d->struct_size < sizeof(s->d) ? d->struct_size : sizeof(s->d));
    if (s->d.max_lod == 0.0f && s->d.min_lod == 0.0f) s->d.max_lod = 1000.0f;
    *out = s;
    return VITRA_OK;
}

void vitra_sampler_destroy(vitra_sampler *s)
{
    if (!s) return;
    vt_virgl_smp_destroy(s);
    free(s);
}
