// raster.c - rasterizing a tile's triangles, in order, into the worker's tile buffer. The
// tile is walked in 2x2 quads; each quad's coverage comes from the three edge functions at the
// pixel centres, and covered quads get depth, 1/w, and perspective-correct varyings from the
// triangle's planes before fragment.c tests, shades, and writes them.
#include "internal.h"

void vt_raster_tile(vt_pass *pass, uint32_t tile, vt_worker *w)
{
    vt_tile *tl = &w->tile;
    const vt_bin *bin = &pass->bins[tile];
    vitra_fs_quad q;
    for (uint32_t n = 0; n < bin->count; n++) {
        const vt_tri *t = &pass->tris[bin->tri[n]];
        const vt_draw *d = &pass->draws[t->draw];
        int x0 = t->minx > tl->x0 ? t->minx : tl->x0;
        int y0 = t->miny > tl->y0 ? t->miny : tl->y0;
        int x1 = t->maxx < tl->x0 + tl->w - 1 ? t->maxx : tl->x0 + tl->w - 1;
        int y1 = t->maxy < tl->y0 + tl->h - 1 ? t->maxy : tl->y0 + tl->h - 1;
        if (x0 > x1 || y0 > y1) continue;
        q.front = t->front;
        for (int qy = y0 & ~1; qy <= y1; qy += 2) {
            for (int qx = x0 & ~1; qx <= x1; qx += 2) {
                uint32_t mask = 0;
                for (int lane = 0; lane < 4; lane++) {
                    int px = qx + (lane & 1), py = qy + (lane >> 1);
                    if (px < x0 || px > x1 || py < y0 || py > y1) continue;
                    int64_t sx = (int64_t)px * 16 + 8, sy = (int64_t)py * 16 + 8;
                    if (t->a[0] * sx + t->b[0] * sy + t->c[0] >= 0 && t->a[1] * sx + t->b[1] * sy + t->c[1] >= 0 &&
                        t->a[2] * sx + t->b[2] * sy + t->c[2] >= 0)
                        mask |= 1u << lane;
                }
                if (!mask) continue;
                for (int lane = 0; lane < 4; lane++) {
                    float fx = (float)(qx + (lane & 1)) + 0.5f, fy = (float)(qy + (lane >> 1)) + 0.5f;
                    q.x[lane] = fx;
                    q.y[lane] = fy;
                    q.z[lane] = t->zplane[0] + t->zplane[1] * fx + t->zplane[2] * fy;
                    float iw = t->wplane[0] + t->wplane[1] * fx + t->wplane[2] * fy;
                    float wv = iw != 0.0f ? 1.0f / iw : 0.0f;
                    for (uint32_t v = 0; v < t->nvar; v++)
                        q.var[v][lane] = (t->vplane[v][0] + t->vplane[v][1] * fx + t->vplane[v][2] * fy) * wv;
                }
                q.mask = mask;
                vt_fragment_quad(pass, d, tl, qx - tl->x0, qy - tl->y0, &q);
            }
        }
    }
}
