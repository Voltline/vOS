// raster.c - rasterizing a tile's triangles, in order, into the worker's tile buffer. The
// tile is walked in 2x2 quads; each quad's coverage comes from the three edge functions at the
// pixel centres, stepped incrementally, and covered quads get depth, 1/w, and perspective-correct
// varyings from the triangle's planes before fragment.c tests, shades, and writes them.
#include "internal.h"

void vt_raster_tile(vt_pass *pass, uint32_t tile, vt_worker *w)
{
    vt_tile *tl = &w->tile;
    const vt_bin *bin = &pass->bins[tile];
    vitra_fs_quad q;
    static const float lx[4] = {0.5f, 1.5f, 0.5f, 1.5f}, ly[4] = {0.5f, 0.5f, 1.5f, 1.5f};
    for (uint32_t n = 0; n < bin->count; n++) {
        const vt_tri *t = &pass->tris[bin->tri[n]];
        const vt_draw *d = &pass->draws[t->draw];
        int x0 = t->minx > tl->x0 ? t->minx : tl->x0;
        int y0 = t->miny > tl->y0 ? t->miny : tl->y0;
        int x1 = t->maxx < tl->x0 + tl->w - 1 ? t->maxx : tl->x0 + tl->w - 1;
        int y1 = t->maxy < tl->y0 + tl->h - 1 ? t->maxy : tl->y0 + tl->h - 1;
        if (x0 > x1 || y0 > y1) continue;
        q.front = t->front;
        int qx0 = x0 & ~1, qy0 = y0 & ~1;
        // Edge values at lane 0 of the first quad, the steps between quads, and each lane's offset
        int64_t row[3], sx[3], sy[3], off[3][4];
        for (int i = 0; i < 3; i++) {
            row[i] = t->a[i] * ((int64_t)qx0 * 16 + 8) + t->b[i] * ((int64_t)qy0 * 16 + 8) + t->c[i];
            sx[i] = t->a[i] * 32;
            sy[i] = t->b[i] * 32;
            off[i][0] = 0;
            off[i][1] = t->a[i] * 16;
            off[i][2] = t->b[i] * 16;
            off[i][3] = t->a[i] * 16 + t->b[i] * 16;
        }
        uint32_t nvar = t->nvar;
        // Plane values step by fixed amounts: per lane within a quad, and per quad along a row.
        // Each row starts from a direct evaluation, so error never builds up over more than a tile.
        float zl[4], wl[4], vl[VT_MAX_VARYINGS][4];
        for (int l = 0; l < 4; l++) {
            zl[l] = t->zplane[1] * (lx[l] - 0.5f) + t->zplane[2] * (ly[l] - 0.5f);
            wl[l] = t->wplane[1] * (lx[l] - 0.5f) + t->wplane[2] * (ly[l] - 0.5f);
            for (uint32_t v = 0; v < nvar; v++) vl[v][l] = t->vplane[v][1] * (lx[l] - 0.5f) + t->vplane[v][2] * (ly[l] - 0.5f);
        }
        float zs = 2.0f * t->zplane[1], ws = 2.0f * t->wplane[1], vs[VT_MAX_VARYINGS];
        for (uint32_t v = 0; v < nvar; v++) vs[v] = 2.0f * t->vplane[v][1];
        for (int qy = qy0; qy <= y1; qy += 2) {
            // Lanes outside the box in y: the top row when y0 is odd, the bottom row past y1
            uint32_t rmask = 0xf;
            if (qy < y0) rmask &= 0xc;
            if (qy + 1 > y1) rmask &= 0x3;
            int64_t e0 = row[0], e1 = row[1], e2 = row[2];
            float cx = (float)qx0 + 0.5f, cy = (float)qy + 0.5f;
            float z0 = t->zplane[0] + t->zplane[1] * cx + t->zplane[2] * cy;
            float w0 = t->wplane[0] + t->wplane[1] * cx + t->wplane[2] * cy;
            float v0[VT_MAX_VARYINGS];
            for (uint32_t v = 0; v < nvar; v++) v0[v] = t->vplane[v][0] + t->vplane[v][1] * cx + t->vplane[v][2] * cy;
            for (int qx = qx0; qx <= x1; qx += 2, e0 += sx[0], e1 += sx[1], e2 += sx[2], z0 += zs, w0 += ws) {
                uint32_t mask = 0;
                for (int l = 0; l < 4; l++) {
                    int64_t v = (e0 + off[0][l]) | (e1 + off[1][l]) | (e2 + off[2][l]);
                    mask |= (uint32_t)(v >= 0) << l;
                }
                if (qx < x0) mask &= 0xa;
                if (qx + 1 > x1) mask &= 0x5;
                mask &= rmask;
                if (!mask) {
                    for (uint32_t v = 0; v < nvar; v++) v0[v] += vs[v];
                    continue;
                }
                float bx = (float)qx, by = (float)qy;
                float iw[4];
                for (int l = 0; l < 4; l++) {
                    q.x[l] = bx + lx[l];
                    q.y[l] = by + ly[l];
                    q.z[l] = z0 + zl[l];
                    float wv = w0 + wl[l];
                    iw[l] = wv != 0.0f ? 1.0f / wv : 0.0f;
                }
                for (uint32_t v = 0; v < nvar; v++) {
                    for (int l = 0; l < 4; l++) q.var[v][l] = (v0[v] + vl[v][l]) * iw[l];
                    v0[v] += vs[v];
                }
                q.mask = mask;
                vt_fragment_quad(pass, d, tl, qx - tl->x0, qy - tl->y0, &q);
            }
            row[0] += sy[0];
            row[1] += sy[1];
            row[2] += sy[2];
        }
    }
}
