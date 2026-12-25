// bin.c - binning: each triangle goes to the bins of the tiles its bounding box touches, except
// tiles that one of its edges leaves wholly outside. Bins keep submission order.
#include "internal.h"

#include <stdlib.h>

// The largest value edge i takes over the pixel centres of a box (x0..x1, y0..y1 in pixels)
static int64_t edge_max(const vt_tri *t, int i, int x0, int y0, int x1, int y1)
{
    int64_t px = (int64_t)(t->a[i] > 0 ? x1 : x0) * 16 + 8;
    int64_t py = (int64_t)(t->b[i] > 0 ? y1 : y0) * 16 + 8;
    return t->a[i] * px + t->b[i] * py + t->c[i];
}

void vt_bin_triangle(vt_pass *pass, uint32_t index)
{
    const vt_tri *t = &pass->tris[index];
    int tx0 = t->minx / VT_TILE, tx1 = t->maxx / VT_TILE;
    int ty0 = t->miny / VT_TILE, ty1 = t->maxy / VT_TILE;
    for (int ty = ty0; ty <= ty1; ty++) {
        for (int tx = tx0; tx <= tx1; tx++) {
            int x0 = tx * VT_TILE, y0 = ty * VT_TILE;
            int x1 = x0 + VT_TILE - 1, y1 = y0 + VT_TILE - 1;
            if (tx0 != tx1 || ty0 != ty1) {
                bool outside = false;
                for (int i = 0; i < 3 && !outside; i++) outside = edge_max(t, i, x0, y0, x1, y1) < 0;
                if (outside) continue;
            }
            vt_bin *b = &pass->bins[ty * pass->tiles_x + tx];
            if (b->count == b->cap) {
                uint32_t cap = b->cap ? b->cap * 2 : 64;
                uint32_t *n = realloc(b->tri, (size_t)cap * sizeof(*n));
                if (!n) { pass->error = VITRA_ERROR_OUT_OF_MEMORY; return; }
                b->tri = n;
                b->cap = cap;
            }
            b->tri[b->count++] = index;
        }
    }
}

void vt_bins_reset(vt_pass *pass)
{
    for (int i = 0; i < pass->tiles_x * pass->tiles_y; i++) pass->bins[i].count = 0;
}
