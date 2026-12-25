// texture.c - texture sampling for fragment shaders: repeat, clamp, and mirror addressing;
// nearest and bilinear filtering; mipmap selection and trilinear filtering from 2x2 quad
// derivatives (vitra_sample_quad).
#include "internal.h"

#include <math.h>

static inline float wrap_unit(float c, vitra_address mode)
{
    if (mode == VITRA_ADDRESS_CLAMP) {
        return c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
    }
    if (mode == VITRA_ADDRESS_MIRROR) {
        float t = c - 2.0f * floorf(c * 0.5f);
        return t >= 1.0f ? (2.0f - t) : t;
    }
    return c - floorf(c);
}

static inline int wrap_index(int i, int dim, vitra_address mode)
{
    if (dim <= 1) return 0;
    if (mode == VITRA_ADDRESS_CLAMP) {
        return i < 0 ? 0 : (i >= dim ? dim - 1 : i);
    }
    if (mode == VITRA_ADDRESS_MIRROR) {
        int period = dim * 2;
        int m = i % period;
        if (m < 0) m += period;
        return m >= dim ? (period - 1 - m) : m;
    }
    int m = i % dim;
    return m < 0 ? m + dim : m;
}

static inline void read_texel(const vitra_texture *t, int level, int x, int y, float out[4])
{
    int w = t->lw[level];
    const uint8_t *p = t->data + t->offset[level] + ((size_t)y * w + x) * t->bpp;
    const float inv = 1.0f / 255.0f;
    switch (t->format) {
    case VITRA_FORMAT_BGRA8:
        out[0] = p[2] * inv; out[1] = p[1] * inv; out[2] = p[0] * inv; out[3] = p[3] * inv;
        break;
    case VITRA_FORMAT_RGBA8:
        out[0] = p[0] * inv; out[1] = p[1] * inv; out[2] = p[2] * inv; out[3] = p[3] * inv;
        break;
    case VITRA_FORMAT_RG8:
        out[0] = p[0] * inv; out[1] = p[1] * inv; out[2] = 0.0f; out[3] = 1.0f;
        break;
    case VITRA_FORMAT_R8:
        out[0] = p[0] * inv; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        break;
    default:
        out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
        break;
    }
}

static void sample_level(const vitra_texture *t, int level, vitra_filter filter,
                         vitra_address au, vitra_address av, float u, float v, float out[4])
{
    int w = t->lw[level];
    int h = t->lh[level];
    float fu = wrap_unit(u, au);
    float fv = wrap_unit(v, av);

    if (filter == VITRA_FILTER_NEAREST) {
        int x = (int)floorf(fu * (float)w);
        int y = (int)floorf(fv * (float)h);
        if (x < 0) x = 0; else if (x >= w) x = w - 1;
        if (y < 0) y = 0; else if (y >= h) y = h - 1;
        read_texel(t, level, x, y, out);
        return;
    }

    float px = fu * (float)w - 0.5f;
    float py = fv * (float)h - 0.5f;
    int x0 = (int)floorf(px);
    int y0 = (int)floorf(py);
    float fx = px - (float)x0;
    float fy = py - (float)y0;
    int ix0 = wrap_index(x0, w, au);
    int ix1 = wrap_index(x0 + 1, w, au);
    int iy0 = wrap_index(y0, h, av);
    int iy1 = wrap_index(y0 + 1, h, av);

    float c00[4], c10[4], c01[4], c11[4];
    read_texel(t, level, ix0, iy0, c00);
    read_texel(t, level, ix1, iy0, c10);
    read_texel(t, level, ix0, iy1, c01);
    read_texel(t, level, ix1, iy1, c11);

    float wx0 = 1.0f - fx, wy0 = 1.0f - fy;
    float w00 = wx0 * wy0, w10 = fx * wy0, w01 = wx0 * fy, w11 = fx * fy;
    for (int ch = 0; ch < 4; ch++) {
        out[ch] = c00[ch] * w00 + c10[ch] * w10 + c01[ch] * w01 + c11[ch] * w11;
    }
}

void vitra_sample_quad(const vitra_texture *t, const vitra_sampler *s,
                       const float u[4], const float v[4], float out[4][4])
{
    if (!t || t->samples != 1 || vt_format_is_depth(t->format)) {
        for (int i = 0; i < 4; i++) {
            out[i][0] = out[i][1] = out[i][2] = 0.0f;
            out[i][3] = 1.0f;
        }
        return;
    }

    vitra_filter mag = s ? s->d.mag : VITRA_FILTER_NEAREST;
    vitra_filter minf = s ? s->d.min : VITRA_FILTER_NEAREST;
    vitra_filter mipf = s ? s->d.mip : VITRA_FILTER_NEAREST;
    vitra_address au = s ? s->d.u : VITRA_ADDRESS_REPEAT;
    vitra_address av = s ? s->d.v : VITRA_ADDRESS_REPEAT;
    float min_lod = s ? s->d.min_lod : 0.0f;
    float max_lod = s ? s->d.max_lod : (float)(t->levels - 1);
    float lod_bias = s ? s->d.lod_bias : 0.0f;
    float max_avail = (float)(t->levels - 1);
    if (max_lod > max_avail) max_lod = max_avail;
    if (min_lod < 0.0f) min_lod = 0.0f;
    if (min_lod > max_lod) min_lod = max_lod;

    // Quad screen-space derivatives for LOD selection.
    float lod = 0.0f;
    if (t->levels > 1 || min_lod > 0.0f || lod_bias != 0.0f) {
        float dux = (u[1] - u[0]) * (float)t->width;
        float dvx = (v[1] - v[0]) * (float)t->height;
        float duy = (u[2] - u[0]) * (float)t->width;
        float dvy = (v[2] - v[0]) * (float)t->height;
        float r1 = dux * dux + dvx * dvx;
        float r2 = duy * duy + dvy * dvy;
        float rho2 = r1 > r2 ? r1 : r2;
        lod = (rho2 > 0.0f ? 0.5f * log2f(rho2) : 0.0f) + lod_bias;
    }
    if (lod < min_lod) lod = min_lod;
    if (lod > max_lod) lod = max_lod;

    vitra_filter filter = lod <= 0.0f ? mag : minf;

    if (t->levels <= 1 || mipf == VITRA_FILTER_NEAREST) {
        int lvl = (int)(lod + 0.5f);
        if (lvl < 0) lvl = 0;
        if (lvl >= t->levels) lvl = t->levels - 1;
        for (int i = 0; i < 4; i++) {
            sample_level(t, lvl, filter, au, av, u[i], v[i], out[i]);
        }
        return;
    }

    // Trilinear mipmap filtering.
    int l0 = (int)floorf(lod);
    if (l0 < 0) l0 = 0;
    if (l0 >= t->levels) l0 = t->levels - 1;
    int l1 = l0 + 1 < t->levels ? l0 + 1 : l0;
    float frac = lod - (float)l0;
    if (l0 == l1 || frac <= 0.0001f) {
        for (int i = 0; i < 4; i++) {
            sample_level(t, l0, filter, au, av, u[i], v[i], out[i]);
        }
        return;
    }
    float f0 = 1.0f - frac;
    for (int i = 0; i < 4; i++) {
        float c0[4], c1[4];
        sample_level(t, l0, filter, au, av, u[i], v[i], c0);
        sample_level(t, l1, filter, au, av, u[i], v[i], c1);
        for (int ch = 0; ch < 4; ch++) {
            out[i][ch] = c0[ch] * f0 + c1[ch] * frac;
        }
    }
}
