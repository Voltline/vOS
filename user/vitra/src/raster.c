// raster.c - rasterizing a tile's triangles, in order, into the worker's tile buffer.
// Walks each triangle's clipped bounding box in 8x8 pixel blocks (trivial reject/accept against
// the three edge functions), then 2x2 quads. Computes single-sample or 4x MSAA per-sample
// coverage, steps depth/1/w/varyings incrementally, and calls vt_fragment_quad().
#include "internal.h"

// Standard 4x MSAA sample offsets in 28.4 fixed point relative to pixel center (8, 8).
static const int64_t msaa_dx[4] = {-2, 6, -6, 2};
static const int64_t msaa_dy[4] = {-6, -2, 2, 6};

void vt_raster_tile(vt_pass *pass, uint32_t tile, vt_worker *w)
{
    vt_tile *tl = &w->tile;
    const vt_bin *bin = &pass->bins[tile];
    int samples = pass->samples;
    bool msaa = (samples == 4);
    int64_t pad = msaa ? 6 : 0; // max |msaa_dx|, |msaa_dy| in 28.4
    vitra_fs_quad q;
    static const float lx[4] = {0.5f, 1.5f, 0.5f, 1.5f}, ly[4] = {0.5f, 0.5f, 1.5f, 1.5f};

    for (uint32_t n = 0; n < bin->count; n++) {
        const vt_tri *t = pass->tri[bin->tri[n]];
        const vt_draw *d = &pass->draws[t->draw];
        int x0 = t->minx > tl->x0 ? t->minx : tl->x0;
        int y0 = t->miny > tl->y0 ? t->miny : tl->y0;
        int x1 = t->maxx < tl->x0 + tl->w - 1 ? t->maxx : tl->x0 + tl->w - 1;
        int y1 = t->maxy < tl->y0 + tl->h - 1 ? t->maxy : tl->y0 + tl->h - 1;
        if (x0 > x1 || y0 > y1) continue;
        q.front = t->front;

        uint32_t nvar = t->nvar;
        int64_t sx[3], sy[3], off[3][4], soff[3][4];
        for (int i = 0; i < 3; i++) {
            sx[i] = t->a[i] * 32;
            sy[i] = t->b[i] * 32;
            off[i][0] = 0;
            off[i][1] = t->a[i] * 16;
            off[i][2] = t->b[i] * 16;
            off[i][3] = t->a[i] * 16 + t->b[i] * 16;
            for (int k = 0; k < 4; k++) soff[i][k] = t->a[i] * msaa_dx[k] + t->b[i] * msaa_dy[k];
        }

        // Plane value deltas per lane and per quad along a row.
        float zl[4], wl[4], vl[VT_MAX_VARYINGS][4];
        for (int l = 0; l < 4; l++) {
            zl[l] = t->zplane[1] * (lx[l] - 0.5f) + t->zplane[2] * (ly[l] - 0.5f);
            wl[l] = t->wplane[1] * (lx[l] - 0.5f) + t->wplane[2] * (ly[l] - 0.5f);
            for (uint32_t v = 0; v < nvar; v++)
                vl[v][l] = t->vplane[v][1] * (lx[l] - 0.5f) + t->vplane[v][2] * (ly[l] - 0.5f);
        }
        float zs = 2.0f * t->zplane[1], ws = 2.0f * t->wplane[1], vs[VT_MAX_VARYINGS];
        float zsy = 2.0f * t->zplane[2], wsy = 2.0f * t->wplane[2], vsy[VT_MAX_VARYINGS];
        for (uint32_t v = 0; v < nvar; v++) {
            vs[v] = 2.0f * t->vplane[v][1];
            vsy[v] = 2.0f * t->vplane[v][2];
        }
        uint8_t full = msaa ? 0xf : 0x1;
        uint8_t full_smask[4] = {full, full, full, full};

        int bx0 = x0 & ~7, by0 = y0 & ~7;
        for (int by = by0; by <= y1; by += 8) {
            int blk_y0 = by > y0 ? by : y0;
            int blk_y1 = by + 7 < y1 ? by + 7 : y1;
            int qy_start = blk_y0 & ~1;
            for (int bx = bx0; bx <= x1; bx += 8) {
                int blk_x0 = bx > x0 ? bx : x0;
                int blk_x1 = bx + 7 < x1 ? bx + 7 : x1;

                // 8x8 block corner coordinates in 28.4 (expanded by pad for MSAA)
                int64_t ex0 = (int64_t)blk_x0 * 16 + 8;
                int64_t ex1 = (int64_t)blk_x1 * 16 + 8;
                int64_t ey0 = (int64_t)blk_y0 * 16 + 8;
                int64_t ey1 = (int64_t)blk_y1 * 16 + 8;
                bool reject = false;
                bool accept = (blk_x0 == bx && blk_x1 == bx + 7 && blk_y0 == by && blk_y1 == by + 7);
                for (int i = 0; i < 3; i++) {
                    int64_t a = t->a[i], b = t->b[i], c = t->c[i];
                    int64_t ax_min = a >= 0 ? a * (ex0 - pad) : a * (ex1 + pad);
                    int64_t ax_max = a >= 0 ? a * (ex1 + pad) : a * (ex0 - pad);
                    int64_t by_min = b >= 0 ? b * (ey0 - pad) : b * (ey1 + pad);
                    int64_t by_max = b >= 0 ? b * (ey1 + pad) : b * (ey0 - pad);
                    if (ax_max + by_max + c < 0) { reject = true; break; }
                    if (ax_min + by_min + c < 0) accept = false;
                }
                if (reject) continue;

                if (accept) {
                    // Row-span fast path for fully covered 8x8 blocks: skip all edge evaluation.
                    float bx0_f = (float)bx + 0.5f, by0_f = (float)by + 0.5f;
                    float zrow = t->zplane[0] + t->zplane[1] * bx0_f + t->zplane[2] * by0_f;
                    float wrow = t->wplane[0] + t->wplane[1] * bx0_f + t->wplane[2] * by0_f;
                    float vrow[VT_MAX_VARYINGS];
                    for (uint32_t v = 0; v < nvar; v++)
                        vrow[v] = t->vplane[v][0] + t->vplane[v][1] * bx0_f + t->vplane[v][2] * by0_f;
                    q.mask = 0xf;
                    for (int qy = by; qy < by + 8; qy += 2) {
                        float z0 = zrow, w0 = wrow, v0[VT_MAX_VARYINGS];
                        for (uint32_t v = 0; v < nvar; v++) v0[v] = vrow[v];
                        float by_f = (float)qy;
                        for (int qx = bx; qx < bx + 8; qx += 2, z0 += zs, w0 += ws) {
                            float bx_f = (float)qx;
                            float iw[4];
                            for (int l = 0; l < 4; l++) {
                                q.x[l] = bx_f + lx[l];
                                q.y[l] = by_f + ly[l];
                                q.z[l] = z0 + zl[l];
                                float wv = w0 + wl[l];
                                iw[l] = wv != 0.0f ? 1.0f / wv : 0.0f;
                            }
                            for (uint32_t v = 0; v < nvar; v++) {
                                for (int l = 0; l < 4; l++) q.var[v][l] = (v0[v] + vl[v][l]) * iw[l];
                                v0[v] += vs[v];
                            }
                            vt_fragment_quad(pass, d, tl, qx - tl->x0, qy - tl->y0, &q, full_smask, t->zplane[1], t->zplane[2]);
                        }
                        zrow += zsy;
                        wrow += wsy;
                        for (uint32_t v = 0; v < nvar; v++) vrow[v] += vsy[v];
                    }
                    continue;
                }

                int qx_start = blk_x0 & ~1;
                int64_t row[3];
                for (int i = 0; i < 3; i++)
                    row[i] = t->a[i] * ((int64_t)qx_start * 16 + 8) + t->b[i] * ((int64_t)qy_start * 16 + 8) + t->c[i];

                for (int qy = qy_start; qy <= blk_y1; qy += 2) {
                    uint32_t rmask = 0xf;
                    if (qy < blk_y0) rmask &= 0xc;
                    if (qy + 1 > blk_y1) rmask &= 0x3;
                    int64_t e0 = row[0], e1 = row[1], e2 = row[2];
                    float cx = (float)qx_start + 0.5f, cy = (float)qy + 0.5f;
                    float z0 = t->zplane[0] + t->zplane[1] * cx + t->zplane[2] * cy;
                    float w0 = t->wplane[0] + t->wplane[1] * cx + t->wplane[2] * cy;
                    float v0[VT_MAX_VARYINGS];
                    for (uint32_t v = 0; v < nvar; v++) v0[v] = t->vplane[v][0] + t->vplane[v][1] * cx + t->vplane[v][2] * cy;

                    for (int qx = qx_start; qx <= blk_x1; qx += 2, e0 += sx[0], e1 += sx[1], e2 += sx[2], z0 += zs, w0 += ws) {
                        uint32_t mask = 0;
                        uint8_t smask[4] = {0, 0, 0, 0};
                        uint32_t bmask = rmask;
                        if (qx < blk_x0) bmask &= 0xa;
                        if (qx + 1 > blk_x1) bmask &= 0x5;
                        if (!msaa) {
                            for (int l = 0; l < 4; l++) {
                                if (!(bmask & (1u << l))) continue;
                                int64_t ev = (e0 + off[0][l]) | (e1 + off[1][l]) | (e2 + off[2][l]);
                                if (ev >= 0) { mask |= (1u << l); smask[l] = 1; }
                            }
                        } else {
                            for (int l = 0; l < 4; l++) {
                                if (!(bmask & (1u << l))) continue;
                                int64_t pe0 = e0 + off[0][l], pe1 = e1 + off[1][l], pe2 = e2 + off[2][l];
                                uint8_t m = 0;
                                for (int k = 0; k < 4; k++) {
                                    int64_t ev = (pe0 + soff[0][k]) | (pe1 + soff[1][k]) | (pe2 + soff[2][k]);
                                    if (ev >= 0) m |= (uint8_t)(1u << k);
                                }
                                if (m) { mask |= (1u << l); smask[l] = m; }
                            }
                        }
                        if (!mask) {
                            for (uint32_t v = 0; v < nvar; v++) v0[v] += vs[v];
                            continue;
                        }
                        float bx_f = (float)qx, by_f = (float)qy;
                        float iw[4];
                        for (int l = 0; l < 4; l++) {
                            q.x[l] = bx_f + lx[l];
                            q.y[l] = by_f + ly[l];
                            q.z[l] = z0 + zl[l];
                            float wv = w0 + wl[l];
                            iw[l] = wv != 0.0f ? 1.0f / wv : 0.0f;
                        }
                        for (uint32_t v = 0; v < nvar; v++) {
                            for (int l = 0; l < 4; l++) q.var[v][l] = (v0[v] + vl[v][l]) * iw[l];
                            v0[v] += vs[v];
                        }
                        q.mask = mask;
                        vt_fragment_quad(pass, d, tl, qx - tl->x0, qy - tl->y0, &q, smask, t->zplane[1], t->zplane[2]);
                    }
                    row[0] += sy[0];
                    row[1] += sy[1];
                    row[2] += sy[2];
                }
            }
        }
    }
}
