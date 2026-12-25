// fragment.c - per-quad fragment work: the early depth test, the fragment shader, the late
// depth test (when the shader writes depth or discards), and the colour and depth writes with
// the write mask. Stencil, blending, and per-sample MSAA coverage arrive in Vitra V4; until
// then an MSAA target gets the same value in all its samples.
#include "internal.h"

#include <string.h>

static inline bool compare(vitra_compare c, uint32_t a, uint32_t b)
{
    // a: the fragment, b: the stored value. Both depth forms keep order as unsigned integers.
    switch (c) {
    case VITRA_COMPARE_ALWAYS: return true;
    case VITRA_COMPARE_NEVER: return false;
    case VITRA_COMPARE_LESS: return a < b;
    case VITRA_COMPARE_LESS_EQUAL: return a <= b;
    case VITRA_COMPARE_EQUAL: return a == b;
    case VITRA_COMPARE_GREATER: return a > b;
    case VITRA_COMPARE_GREATER_EQUAL: return a >= b;
    case VITRA_COMPARE_NOT_EQUAL: return a != b;
    }
    return true;
}

// The stored form of a depth value, clamped to 0..1
static inline uint32_t depth_bits(bool d24, float z)
{
    z = z > 0.0f ? (z < 1.0f ? z : 1.0f) : 0.0f;
    if (d24) return (uint32_t)((double)z * 16777215.0 + 0.5);
    uint32_t b;
    memcpy(&b, &z, 4);
    return b;
}

static inline uint32_t depth_test(const vitra_pipeline_desc *p, const uint32_t *row0, int s, bool d24,
                                  const float z[4], uint32_t mask, uint32_t bits[4])
{
    for (int lane = 0; lane < 4; lane++) bits[lane] = depth_bits(d24, z[lane]);
    if (!p->depth_test) return mask;
    for (int lane = 0; lane < 4; lane++) {
        if (!(mask & (1u << lane))) continue;
        uint32_t stored = row0[((lane >> 1) * VT_TILE + (lane & 1)) * s];
        if (d24) stored &= 0xffffffu;
        if (!compare(p->depth_compare, bits[lane], stored)) mask &= ~(1u << lane);
    }
    return mask;
}

// One multiply and one conversion, then an integer clamp: float compares cost more than integer
// ones under emulation. NaN converts to an unspecified value, clamped to 0..255 all the same.
static inline uint32_t unorm8(float v)
{
    int32_t i = (int32_t)(v * 255.0f + 0.5f);
    return (uint32_t)(i < 0 ? 0 : i > 255 ? 255 : i);
}

void vt_fragment_quad(const vt_pass *pass, const vt_draw *d, vt_tile *tl, int lx, int ly, vitra_fs_quad *q)
{
    const vitra_pipeline_desc *p = &d->pipeline->d;
    const vitra_texture *dt = pass->desc.depth;
    bool d24 = dt && dt->format == VITRA_FORMAT_D24S8;
    bool late = (p->flags & (VITRA_PIPELINE_WRITES_DEPTH | VITRA_PIPELINE_DISCARDS)) != 0;
    int s = pass->samples;
    size_t at0 = ((size_t)ly * VT_TILE + lx) * s;
    uint32_t bits[4];
    uint32_t mask = q->mask;
    if (dt && !late) {
        mask = depth_test(p, tl->depth + at0, s, d24, q->z, mask, bits);
        if (!mask) return;
        q->mask = mask;
    }
    vitra_fs_out out;
    out.discard = 0;
    if (late) memcpy(out.depth, q->z, sizeof(out.depth));
    p->fragment_fn(p->user, &d->bindings, q, &out);
    mask &= ~out.discard;
    if (dt && late) mask = depth_test(p, tl->depth + at0, s, d24, out.depth, mask, bits);
    if (!mask) return;
    vitra_format cf = pass->desc.color ? pass->desc.color->format : VITRA_FORMAT_NONE;
    uint32_t px[4];
    uint32_t keep = 0;                       // bits of the stored colour that the write mask keeps
    if (cf == VITRA_FORMAT_BGRA8 || cf == VITRA_FORMAT_RGBA8) {
        // R G B A as bytes: BGRA8 stores them at bits 16 8 0 24, RGBA8 at 0 8 16 24
        int rs = cf == VITRA_FORMAT_BGRA8 ? 16 : 0, bs = 16 - rs;
        for (int l = 0; l < 4; l++)
            px[l] = unorm8(out.color[0][l]) << rs | unorm8(out.color[1][l]) << 8 | unorm8(out.color[2][l]) << bs |
                    unorm8(out.color[3][l]) << 24;
        if (p->write_mask != VITRA_WRITE_ALL) {
            int sh[4] = {rs, 8, bs, 24};
            for (int c = 0; c < 4; c++) if (!(p->write_mask & (1u << c))) keep |= 0xffu << sh[c];
        }
    } else if (cf != VITRA_FORMAT_NONE) {
        for (int l = 0; l < 4; l++) {
            float rgba[4] = {out.color[0][l], out.color[1][l], out.color[2][l], out.color[3][l]};
            px[l] = vt_pack_color(cf, rgba);
        }
    }
    bool zwrite = dt && p->depth_write;
    for (int lane = 0; lane < 4; lane++) {
        if (!(mask & (1u << lane))) continue;
        size_t at = at0 + ((size_t)(lane >> 1) * VT_TILE + (lane & 1)) * s;
        for (int k = 0; k < s; k++) {
            if (cf != VITRA_FORMAT_NONE) tl->color[at + k] = (tl->color[at + k] & keep) | (px[lane] & ~keep);
            if (zwrite) tl->depth[at + k] = d24 ? (tl->depth[at + k] & 0xff000000u) | bits[lane] : bits[lane];
        }
    }
}
