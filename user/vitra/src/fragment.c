// fragment.c - per-quad fragment work: depth and stencil tests (early or late), fragment shader
// call, blending, colour write masks, and per-sample 4x MSAA depth/stencil/colour writes.
#include "internal.h"

#include <string.h>

// Standard 4x MSAA sample offsets in pixels relative to pixel center.
static const float msaa_ox[4] = {-0.125f, 0.375f, -0.375f, 0.125f};
static const float msaa_oy[4] = {-0.375f, -0.125f, 0.125f, 0.375f};

static inline bool compare(vitra_compare c, uint32_t a, uint32_t b)
{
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

static inline uint8_t stencil_apply(vitra_stencil_op op, uint8_t cur, uint8_t ref)
{
    switch (op) {
    case VITRA_STENCIL_KEEP: return cur;
    case VITRA_STENCIL_ZERO: return 0;
    case VITRA_STENCIL_REPLACE: return ref;
    case VITRA_STENCIL_INCR_CLAMP: return cur < 255 ? (uint8_t)(cur + 1) : 255;
    case VITRA_STENCIL_DECR_CLAMP: return cur > 0 ? (uint8_t)(cur - 1) : 0;
    case VITRA_STENCIL_INVERT: return (uint8_t)(~cur);
    case VITRA_STENCIL_INCR_WRAP: return (uint8_t)(cur + 1);
    case VITRA_STENCIL_DECR_WRAP: return (uint8_t)(cur - 1);
    }
    return cur;
}

static inline uint32_t depth_bits(bool d24, float z)
{
    z = z > 0.0f ? (z < 1.0f ? z : 1.0f) : 0.0f;
    if (d24) return (uint32_t)((double)z * 16777215.0 + 0.5);
    uint32_t b;
    memcpy(&b, &z, 4);
    return b;
}

static inline uint32_t unorm8(float v)
{
    int32_t i = (int32_t)(v * 255.0f + 0.5f);
    return (uint32_t)(i < 0 ? 0 : i > 255 ? 255 : i);
}

static inline void blend_factor_rgb(vitra_blend_factor f, const float src[4], const float dst[4],
                                    const float cnst[4], float out[3])
{
    switch (f) {
    case VITRA_BLEND_ZERO: out[0] = out[1] = out[2] = 0.0f; return;
    case VITRA_BLEND_ONE: out[0] = out[1] = out[2] = 1.0f; return;
    case VITRA_BLEND_SRC_COLOR: out[0] = src[0]; out[1] = src[1]; out[2] = src[2]; return;
    case VITRA_BLEND_ONE_MINUS_SRC_COLOR: out[0] = 1.0f - src[0]; out[1] = 1.0f - src[1]; out[2] = 1.0f - src[2]; return;
    case VITRA_BLEND_DST_COLOR: out[0] = dst[0]; out[1] = dst[1]; out[2] = dst[2]; return;
    case VITRA_BLEND_ONE_MINUS_DST_COLOR: out[0] = 1.0f - dst[0]; out[1] = 1.0f - dst[1]; out[2] = 1.0f - dst[2]; return;
    case VITRA_BLEND_SRC_ALPHA: out[0] = out[1] = out[2] = src[3]; return;
    case VITRA_BLEND_ONE_MINUS_SRC_ALPHA: out[0] = out[1] = out[2] = 1.0f - src[3]; return;
    case VITRA_BLEND_DST_ALPHA: out[0] = out[1] = out[2] = dst[3]; return;
    case VITRA_BLEND_ONE_MINUS_DST_ALPHA: out[0] = out[1] = out[2] = 1.0f - dst[3]; return;
    case VITRA_BLEND_CONSTANT: out[0] = cnst[0]; out[1] = cnst[1]; out[2] = cnst[2]; return;
    case VITRA_BLEND_ONE_MINUS_CONSTANT: out[0] = 1.0f - cnst[0]; out[1] = 1.0f - cnst[1]; out[2] = 1.0f - cnst[2]; return;
    }
    out[0] = out[1] = out[2] = 1.0f;
}

static inline float blend_factor_a(vitra_blend_factor f, const float src[4], const float dst[4], const float cnst[4])
{
    switch (f) {
    case VITRA_BLEND_ZERO: return 0.0f;
    case VITRA_BLEND_ONE: return 1.0f;
    case VITRA_BLEND_SRC_COLOR:
    case VITRA_BLEND_SRC_ALPHA: return src[3];
    case VITRA_BLEND_ONE_MINUS_SRC_COLOR:
    case VITRA_BLEND_ONE_MINUS_SRC_ALPHA: return 1.0f - src[3];
    case VITRA_BLEND_DST_COLOR:
    case VITRA_BLEND_DST_ALPHA: return dst[3];
    case VITRA_BLEND_ONE_MINUS_DST_COLOR:
    case VITRA_BLEND_ONE_MINUS_DST_ALPHA: return 1.0f - dst[3];
    case VITRA_BLEND_CONSTANT: return cnst[3];
    case VITRA_BLEND_ONE_MINUS_CONSTANT: return 1.0f - cnst[3];
    }
    return 1.0f;
}

static inline float blend_apply_op(vitra_blend_op op, float s, float sf, float d, float df)
{
    switch (op) {
    case VITRA_BLEND_ADD: return s * sf + d * df;
    case VITRA_BLEND_SUBTRACT: return s * sf - d * df;
    case VITRA_BLEND_REVERSE_SUBTRACT: return d * df - s * sf;
    case VITRA_BLEND_MIN: return s < d ? s : d;
    case VITRA_BLEND_MAX: return s > d ? s : d;
    }
    return s;
}

static inline uint32_t blend_pixel(const vitra_pipeline_desc *p, vitra_format cf,
                                   const float src[4], uint32_t dst_word)
{
    int rs = (cf == VITRA_FORMAT_BGRA8) ? 16 : 0;
    int bs = 16 - rs;
    float dst[4] = {
        ((dst_word >> rs) & 0xffu) * (1.0f / 255.0f),
        ((dst_word >> 8) & 0xffu) * (1.0f / 255.0f),
        ((dst_word >> bs) & 0xffu) * (1.0f / 255.0f),
        ((dst_word >> 24) & 0xffu) * (1.0f / 255.0f),
    };
    float sf[3], df[3];
    blend_factor_rgb(p->src_color, src, dst, p->blend_constant, sf);
    blend_factor_rgb(p->dst_color, src, dst, p->blend_constant, df);
    float sfa = blend_factor_a(p->src_alpha, src, dst, p->blend_constant);
    float dfa = blend_factor_a(p->dst_alpha, src, dst, p->blend_constant);
    float r = blend_apply_op(p->color_op, src[0], sf[0], dst[0], df[0]);
    float g = blend_apply_op(p->color_op, src[1], sf[1], dst[1], df[1]);
    float b = blend_apply_op(p->color_op, src[2], sf[2], dst[2], df[2]);
    float a = blend_apply_op(p->alpha_op, src[3], sfa, dst[3], dfa);
    return (unorm8(r) << rs) | (unorm8(g) << 8) | (unorm8(b) << bs) | (unorm8(a) << 24);
}

static inline uint32_t depth_stencil_test(const vitra_pipeline_desc *p, const vt_draw *d,
                                          uint32_t *depth_buf, size_t at0, int s, bool d24,
                                          bool do_stencil, bool front,
                                          const float z[4], float dzdx, float dzdy,
                                          const uint8_t in_smask[4],
                                          uint8_t pass_smask[4], uint32_t bits[4][4])
{
    const vitra_stencil_face *face = front ? &p->stencil_front : &p->stencil_back;
    uint8_t ref = (uint8_t)(d->stencil_ref & 0xffu);
    uint8_t rmask = p->stencil_read_mask;
    uint8_t wmask = p->stencil_write_mask;
    uint32_t lane_mask = 0;

    for (int lane = 0; lane < 4; lane++) {
        uint8_t sm = in_smask[lane];
        pass_smask[lane] = 0;
        if (!sm) continue;
        size_t at = at0 + ((size_t)(lane >> 1) * VT_TILE + (lane & 1)) * s;
        for (int k = 0; k < s; k++) {
            if (!(sm & (1u << k))) continue;
            float sz = (s == 4) ? (z[lane] + dzdx * msaa_ox[k] + dzdy * msaa_oy[k]) : z[lane];
            uint32_t zval = depth_bits(d24, sz);
            bits[lane][k] = zval;
            uint32_t stored = depth_buf[at + k];
            uint8_t st = d24 ? (uint8_t)(stored >> 24) : 0;
            uint32_t dz = d24 ? (stored & 0xffffffu) : stored;

            if (do_stencil) {
                if (!compare(face->compare, (uint32_t)(ref & rmask), (uint32_t)(st & rmask))) {
                    uint8_t ns = stencil_apply(face->fail, st, ref);
                    ns = (uint8_t)((st & ~wmask) | (ns & wmask));
                    depth_buf[at + k] = (stored & 0x00ffffffu) | ((uint32_t)ns << 24);
                    continue;
                }
            }
            if (p->depth_test && !compare(p->depth_compare, zval, dz)) {
                if (do_stencil) {
                    uint8_t ns = stencil_apply(face->depth_fail, st, ref);
                    ns = (uint8_t)((st & ~wmask) | (ns & wmask));
                    depth_buf[at + k] = (stored & 0x00ffffffu) | ((uint32_t)ns << 24);
                }
                continue;
            }
            if (do_stencil) {
                uint8_t ns = stencil_apply(face->pass, st, ref);
                ns = (uint8_t)((st & ~wmask) | (ns & wmask));
                depth_buf[at + k] = (stored & 0x00ffffffu) | ((uint32_t)ns << 24);
            }
            pass_smask[lane] |= (uint8_t)(1u << k);
        }
        if (pass_smask[lane]) lane_mask |= (1u << lane);
    }
    return lane_mask;
}

void vt_fragment_quad(const vt_pass *pass, const vt_draw *d, vt_tile *tl, int lx, int ly,
                      vitra_fs_quad *q, const uint8_t sample_mask[4], float dzdx, float dzdy)
{
    const vitra_pipeline_desc *p = &d->pipeline->d;
    const vitra_texture *dt = pass->desc.depth;
    bool d24 = dt && dt->format == VITRA_FORMAT_D24S8;
    bool do_stencil = d24 && p->stencil_test;
    bool late = (p->flags & (VITRA_PIPELINE_WRITES_DEPTH | VITRA_PIPELINE_DISCARDS)) != 0;
    int s = pass->samples;
    size_t at0 = ((size_t)ly * VT_TILE + lx) * s;

    uint32_t bits[4][4];
    uint8_t pass_smask[4] = {sample_mask[0], sample_mask[1], sample_mask[2], sample_mask[3]};
    uint32_t mask = q->mask;

    if (dt && !late) {
        if (!do_stencil && s == 1) {
            // Fast path: single-sample depth-only early test.
            uint32_t next_mask = 0;
            for (int lane = 0; lane < 4; lane++) {
                uint32_t zb = depth_bits(d24, q->z[lane]);
                bits[lane][0] = zb;
                if (!(mask & (1u << lane))) continue;
                uint32_t stored = tl->depth[at0 + (size_t)(lane >> 1) * VT_TILE + (lane & 1)];
                if (d24) stored &= 0xffffffu;
                if (!p->depth_test || compare(p->depth_compare, zb, stored)) {
                    next_mask |= (1u << lane);
                    pass_smask[lane] = 1;
                } else {
                    pass_smask[lane] = 0;
                }
            }
            mask = next_mask;
        } else {
            mask = depth_stencil_test(p, d, tl->depth, at0, s, d24, do_stencil, q->front != 0,
                                      q->z, dzdx, dzdy, sample_mask, pass_smask, bits);
        }
        if (!mask) return;
        q->mask = mask;
    }

    vitra_fs_out out;
    out.discard = 0;
    if (late) memcpy(out.depth, q->z, sizeof(out.depth));
    p->fragment_fn(p->user, &d->bindings, q, &out);
    mask &= ~out.discard;
    if (!mask) return;

    if (dt && late) {
        uint8_t live_smask[4];
        for (int l = 0; l < 4; l++) live_smask[l] = (out.discard & (1u << l)) ? 0 : sample_mask[l];
        mask = depth_stencil_test(p, d, tl->depth, at0, s, d24, do_stencil, q->front != 0,
                                  out.depth, dzdx, dzdy, live_smask, pass_smask, bits);
        if (!mask) return;
    }

    vitra_format cf = pass->desc.color ? pass->desc.color->format : VITRA_FORMAT_NONE;
    bool zwrite = dt && p->depth_write;
    bool do_blend = p->blend && (cf == VITRA_FORMAT_BGRA8 || cf == VITRA_FORMAT_RGBA8);

    uint32_t keep = 0;
    int rs = (cf == VITRA_FORMAT_BGRA8) ? 16 : 0;
    int bs = 16 - rs;
    if (p->write_mask != VITRA_WRITE_ALL && (cf == VITRA_FORMAT_BGRA8 || cf == VITRA_FORMAT_RGBA8)) {
        int sh[4] = {rs, 8, bs, 24};
        for (int c = 0; c < 4; c++) if (!(p->write_mask & (1u << c))) keep |= 0xffu << sh[c];
    }

    if (!do_blend && (cf == VITRA_FORMAT_BGRA8 || cf == VITRA_FORMAT_RGBA8 || cf == VITRA_FORMAT_NONE)) {
        uint32_t px[4] = {0, 0, 0, 0};
        if (cf != VITRA_FORMAT_NONE) {
            for (int l = 0; l < 4; l++) {
                if (!(mask & (1u << l))) continue;
                px[l] = (unorm8(out.color[0][l]) << rs) | (unorm8(out.color[1][l]) << 8) |
                        (unorm8(out.color[2][l]) << bs) | (unorm8(out.color[3][l]) << 24);
            }
        }
        for (int lane = 0; lane < 4; lane++) {
            uint8_t sm = pass_smask[lane];
            if (!sm || !(mask & (1u << lane))) continue;
            size_t at = at0 + ((size_t)(lane >> 1) * VT_TILE + (lane & 1)) * s;
            for (int k = 0; k < s; k++) {
                if (!(sm & (1u << k))) continue;
                if (cf != VITRA_FORMAT_NONE) tl->color[at + k] = (tl->color[at + k] & keep) | (px[lane] & ~keep);
                if (zwrite) tl->depth[at + k] = d24 ? (tl->depth[at + k] & 0xff000000u) | bits[lane][k] : bits[lane][k];
            }
        }
        return;
    }

    for (int lane = 0; lane < 4; lane++) {
        uint8_t sm = pass_smask[lane];
        if (!sm || !(mask & (1u << lane))) continue;
        float rgba[4] = {out.color[0][lane], out.color[1][lane], out.color[2][lane], out.color[3][lane]};
        size_t at = at0 + ((size_t)(lane >> 1) * VT_TILE + (lane & 1)) * s;
        for (int k = 0; k < s; k++) {
            if (!(sm & (1u << k))) continue;
            if (cf != VITRA_FORMAT_NONE) {
                uint32_t dst_w = tl->color[at + k];
                uint32_t out_w = do_blend ? blend_pixel(p, cf, rgba, dst_w) : vt_pack_color(cf, rgba);
                tl->color[at + k] = (dst_w & keep) | (out_w & ~keep);
            }
            if (zwrite) tl->depth[at + k] = d24 ? (tl->depth[at + k] & 0xff000000u) | bits[lane][k] : bits[lane][k];
        }
    }
}
