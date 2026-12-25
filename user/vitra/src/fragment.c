// fragment.c - per-quad fragment work: the early depth test, the fragment shader, the late
// depth test (when the shader writes depth or discards), and the colour and depth writes with
// the write mask. Stencil, blending, and per-sample MSAA coverage arrive in Vitra V4; until
// then an MSAA target gets the same value in all its samples.
#include "internal.h"

#include <string.h>

static bool compare(vitra_compare c, uint32_t a, uint32_t b, bool is_float)
{
    // a: the fragment, b: the stored value. D32F values in 0..1 compare as their bits.
    (void)is_float;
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

// The stored form of a depth value, compared as an unsigned integer (both forms keep order for 0..1)
static uint32_t depth_bits(vitra_format f, float z)
{
    if (!(z > 0.0f)) z = 0.0f;
    if (z > 1.0f) z = 1.0f;
    if (f == VITRA_FORMAT_D24S8) return (uint32_t)((double)z * 16777215.0 + 0.5);
    uint32_t b;
    memcpy(&b, &z, 4);
    return b;
}

static uint32_t depth_test(const vt_pass *pass, const vitra_pipeline_desc *p, vt_tile *tl, int lx, int ly,
                           const float z[4], uint32_t mask, uint32_t bits[4])
{
    vitra_format f = pass->desc.depth->format;
    int s = pass->samples;
    for (int lane = 0; lane < 4; lane++) {
        if (!(mask & (1u << lane))) continue;
        bits[lane] = depth_bits(f, z[lane]);
        if (!p->depth_test) continue;
        uint32_t stored = tl->depth[((size_t)(ly + (lane >> 1)) * VT_TILE + lx + (lane & 1)) * s];
        if (f == VITRA_FORMAT_D24S8) stored &= 0xffffffu;
        if (!compare(p->depth_compare, bits[lane], stored, f == VITRA_FORMAT_D32F)) mask &= ~(1u << lane);
    }
    return mask;
}

void vt_fragment_quad(const vt_pass *pass, const vt_draw *d, vt_tile *tl, int lx, int ly, vitra_fs_quad *q)
{
    const vitra_pipeline_desc *p = &d->pipeline->d;
    bool has_depth = pass->desc.depth != NULL;
    bool late = (p->flags & (VITRA_PIPELINE_WRITES_DEPTH | VITRA_PIPELINE_DISCARDS)) != 0;
    uint32_t bits[4] = {0};
    uint32_t mask = q->mask;
    if (has_depth && !late) {
        mask = depth_test(pass, p, tl, lx, ly, q->z, mask, bits);
        if (!mask) return;
        q->mask = mask;
    }
    vitra_fs_out out;
    out.discard = 0;
    memcpy(out.depth, q->z, sizeof(out.depth));
    p->fragment_fn(p->user, &d->bindings, q, &out);
    mask &= ~out.discard;
    if (has_depth && late) mask = depth_test(pass, p, tl, lx, ly, out.depth, mask, bits);
    if (!mask) return;
    int s = pass->samples;
    vitra_format cf = pass->desc.color ? pass->desc.color->format : VITRA_FORMAT_NONE;
    uint32_t keep = 0;                       // bits of the stored colour that the write mask keeps
    if (cf != VITRA_FORMAT_NONE && p->write_mask != VITRA_WRITE_ALL) {
        // R G B A as bytes: BGRA8 stores them at bits 16 8 0 24, RGBA8 at 0 8 16 24
        static const int shift_bgra[4] = {16, 8, 0, 24}, shift_rgba[4] = {0, 8, 16, 24};
        const int *sh = cf == VITRA_FORMAT_BGRA8 ? shift_bgra : shift_rgba;
        for (int c = 0; c < 4; c++) if (!(p->write_mask & (1u << c))) keep |= 0xffu << sh[c];
    }
    for (int lane = 0; lane < 4; lane++) {
        if (!(mask & (1u << lane))) continue;
        size_t at = ((size_t)(ly + (lane >> 1)) * VT_TILE + lx + (lane & 1)) * s;
        if (cf != VITRA_FORMAT_NONE) {
            float rgba[4] = {out.color[0][lane], out.color[1][lane], out.color[2][lane], out.color[3][lane]};
            uint32_t c = vt_pack_color(cf, rgba);
            for (int k = 0; k < s; k++) tl->color[at + k] = (tl->color[at + k] & keep) | (c & ~keep);
        }
        if (has_depth && p->depth_write) {
            for (int k = 0; k < s; k++) {
                uint32_t *dp = &tl->depth[at + k];
                *dp = pass->desc.depth->format == VITRA_FORMAT_D24S8 ? (*dp & 0xff000000u) | bits[lane] : bits[lane];
            }
        }
    }
}
