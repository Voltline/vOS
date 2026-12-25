// setup.c - triangle setup: snaps the vertices to 28.4 fixed point, builds the three edge
// functions with the top-left fill rule, the bounding box, and the planes that interpolate
// depth, 1/w, and each varying/w across the screen, then bins the triangle
#include "internal.h"

#include <math.h>
#include <stdlib.h>

static int32_t snap(float v) { return (int32_t)lrintf(v * 16.0f); }

// One plane f = p0 + p1*x + p2*y through the three vertices' values (x, y in pixels)
static void plane(float out[3], const float x[3], const float y[3], const float f[3], float inv_area)
{
    float dx1 = x[1] - x[0], dy1 = y[1] - y[0], dx2 = x[2] - x[0], dy2 = y[2] - y[0];
    float df1 = f[1] - f[0], df2 = f[2] - f[0];
    float a = (df1 * dy2 - df2 * dy1) * inv_area;
    float b = (df2 * dx1 - df1 * dx2) * inv_area;
    out[0] = f[0] - a * x[0] - b * y[0];
    out[1] = a;
    out[2] = b;
}

void vt_setup_triangle(vt_pass *pass, uint32_t draw, const vt_wvertex *v0, const vt_wvertex *v1, const vt_wvertex *v2, bool front)
{
    const vt_draw *d = &pass->draws[draw];
    const vt_wvertex *v[3] = {v0, v1, v2};
    int32_t X[3], Y[3];
    for (int i = 0; i < 3; i++) { X[i] = snap(v[i]->x); Y[i] = snap(v[i]->y); }
    int64_t area = (int64_t)(X[1] - X[0]) * (Y[2] - Y[0]) - (int64_t)(X[2] - X[0]) * (Y[1] - Y[0]);
    if (area == 0) return;
    if (area < 0) {                         // make the winding positive: swap v1 and v2
        const vt_wvertex *t = v[1]; v[1] = v[2]; v[2] = t;
        int32_t tx = X[1]; X[1] = X[2]; X[2] = tx;
        int32_t ty = Y[1]; Y[1] = Y[2]; Y[2] = ty;
        area = -area;
    }
    // Bounding box of pixel centres (at +8 in 28.4), clipped to the scissor
    int32_t mnx = X[0], mxx = X[0], mny = Y[0], mxy = Y[0];
    for (int i = 1; i < 3; i++) {
        if (X[i] < mnx) mnx = X[i];
        if (X[i] > mxx) mxx = X[i];
        if (Y[i] < mny) mny = Y[i];
        if (Y[i] > mxy) mxy = Y[i];
    }
    int minx = (mnx - 8 + 15) >> 4, maxx = (mxx - 8) >> 4;
    int miny = (mny - 8 + 15) >> 4, maxy = (mxy - 8) >> 4;
    if (minx < d->scissor[0]) minx = d->scissor[0];
    if (miny < d->scissor[1]) miny = d->scissor[1];
    if (maxx > d->scissor[2] - 1) maxx = d->scissor[2] - 1;
    if (maxy > d->scissor[3] - 1) maxy = d->scissor[3] - 1;
    if (minx > maxx || miny > maxy) return;
    if (pass->ntris == pass->cap_tris) {
        uint32_t cap = pass->cap_tris ? pass->cap_tris * 2 : 256;
        vt_tri *t = realloc(pass->tris, (size_t)cap * sizeof(*t));
        if (!t) { pass->error = VITRA_ERROR_OUT_OF_MEMORY; return; }
        pass->tris = t;
        pass->cap_tris = cap;
    }
    vt_tri *t = &pass->tris[pass->ntris];
    for (int i = 0; i < 3; i++) {
        int j = i, k = (i + 1) % 3;
        int64_t dx = X[k] - X[j], dy = Y[k] - Y[j];
        // e(p) = dx*(py - Yj) - dy*(px - Xj), positive inside
        t->a[i] = -dy;
        t->b[i] = dx;
        t->c[i] = dy * X[j] - dx * Y[j];
        // Top-left rule: with this winding (clockwise on screen), a top edge runs left to right
        // along a row and a left edge runs upwards. Pixels exactly on other edges are left out.
        bool top_left = (dy == 0 && dx > 0) || dy < 0;
        if (!top_left) t->c[i] -= 1;
        t->x[i] = X[i];
        t->y[i] = Y[i];
    }
    t->minx = minx; t->maxx = maxx; t->miny = miny; t->maxy = maxy;
    float x[3], y[3], f[3];
    for (int i = 0; i < 3; i++) { x[i] = X[i] / 16.0f; y[i] = Y[i] / 16.0f; }
    float inv_area = 1.0f / ((x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]));
    for (int i = 0; i < 3; i++) f[i] = v[i]->z;
    plane(t->zplane, x, y, f, inv_area);
    for (int i = 0; i < 3; i++) f[i] = v[i]->inv_w;
    plane(t->wplane, x, y, f, inv_area);
    t->nvar = d->pipeline->d.nvaryings;
    for (uint32_t n = 0; n < t->nvar; n++) {
        for (int i = 0; i < 3; i++) f[i] = v[i]->var[n] * v[i]->inv_w;
        plane(t->vplane[n], x, y, f, inv_area);
    }
    t->draw = draw;
    t->front = front;
    vt_bin_triangle(pass, pass->ntris++);
}
