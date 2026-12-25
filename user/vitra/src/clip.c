// clip.c - primitive assembly, clipping, culling, and the viewport transform. Triangles are
// clipped against the near and far planes (0 <= z <= w) and against a guard band 64 viewports
// wide in x and y, so that nothing past the guard band reaches the 28.4 fixed-point setup.
#include "internal.h"

#include <string.h>

#define GUARD 64.0f
#define MAX_POLY 12

typedef struct { float pos[4]; float var[VT_MAX_VARYINGS]; } cvert;

// Signed distance to each plane; inside is >= 0
static float plane_dist(const cvert *v, int plane)
{
    const float *p = v->pos;
    switch (plane) {
    case 0: return p[2];                    // near: z >= 0
    case 1: return p[3] - p[2];             // far: z <= w
    case 2: return GUARD * p[3] + p[0];     // left
    case 3: return GUARD * p[3] - p[0];     // right
    case 4: return GUARD * p[3] + p[1];     // bottom
    default: return GUARD * p[3] - p[1];    // top
    }
}

static void lerp(cvert *out, const cvert *a, const cvert *b, float t, uint32_t nvar)
{
    for (int i = 0; i < 4; i++) out->pos[i] = a->pos[i] + (b->pos[i] - a->pos[i]) * t;
    for (uint32_t i = 0; i < nvar; i++) out->var[i] = a->var[i] + (b->var[i] - a->var[i]) * t;
}

// Sutherland-Hodgman against one plane; returns the new vertex count
static int clip_plane(cvert *out, const cvert *in, int n, int plane, uint32_t nvar)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        const cvert *a = &in[i], *b = &in[(i + 1) % n];
        float da = plane_dist(a, plane), db = plane_dist(b, plane);
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0) && m < MAX_POLY) {
            // Interpolate from the inside vertex, so that both triangles of a shared edge get the same point
            if (da >= 0) lerp(&out[m++], a, b, da / (da - db), nvar);
            else lerp(&out[m++], b, a, db / (db - da), nvar);
        }
        if (m >= MAX_POLY) break;
    }
    return m;
}

static void to_window(const vt_draw *d, const cvert *c, vt_wvertex *w, uint32_t nvar)
{
    float iw = 1.0f / c->pos[3];
    const float *vp = d->viewport;
    w->x = vp[0] + (c->pos[0] * iw + 1.0f) * 0.5f * vp[2];
    w->y = vp[1] + (1.0f - c->pos[1] * iw) * 0.5f * vp[3];
    w->z = vp[4] + c->pos[2] * iw * (vp[5] - vp[4]);
    w->inv_w = iw;
    memcpy(w->var, c->var, nvar * sizeof(float));
}

static void triangle(vt_pass *pass, uint32_t draw, const vt_vertex *a, const vt_vertex *b, const vt_vertex *c)
{
    const vt_draw *d = &pass->draws[draw];
    const vitra_pipeline_desc *p = &d->pipeline->d;
    uint32_t nvar = p->nvaryings;
    const vt_vertex *in[3] = {a, b, c};
    // Which planes the vertices are outside of
    uint32_t out_all = 0x3f, out_any = 0;
    cvert poly[2][MAX_POLY];
    for (int i = 0; i < 3; i++) {
        memcpy(poly[0][i].pos, in[i]->pos, sizeof(poly[0][i].pos));
        memcpy(poly[0][i].var, in[i]->var, nvar * sizeof(float));
        uint32_t o = 0;
        for (int pl = 0; pl < 6; pl++) if (plane_dist(&poly[0][i], pl) < 0) o |= 1u << pl;
        out_all &= o;
        out_any |= o;
    }
    if (out_all) return;                    // wholly outside one plane
    int n = 3, cur = 0;
    for (int pl = 0; pl < 6 && out_any; pl++) {
        if (!(out_any & (1u << pl))) continue;
        n = clip_plane(poly[cur ^ 1], poly[cur], n, pl, nvar);
        cur ^= 1;
        if (n < 3) return;
    }
    vt_wvertex w[MAX_POLY];
    for (int i = 0; i < n; i++) {
        if (!(poly[cur][i].pos[3] > 0.0f)) return;   // w <= 0 survives only for degenerate input
        to_window(d, &poly[cur][i], &w[i], nvar);
    }
    // Facing, from the whole polygon's signed area in window space (y down)
    float area = 0.0f;
    for (int i = 1; i + 1 < n; i++)
        area += (w[i].x - w[0].x) * (w[i + 1].y - w[0].y) - (w[i + 1].x - w[0].x) * (w[i].y - w[0].y);
    if (area == 0.0f || area != area) return;
    bool ccw = area < 0.0f;                 // counter-clockwise in clip space, where y points up
    bool front = p->front_face == VITRA_CCW ? ccw : !ccw;
    if ((p->cull == VITRA_CULL_BACK && !front) || (p->cull == VITRA_CULL_FRONT && front)) return;
    for (int i = 1; i + 1 < n; i++) vt_setup_triangle(pass, draw, &w[0], &w[i], &w[i + 1], front);
}

void vt_assemble(vt_pass *pass, uint32_t draw, const vt_vertex *verts, const uint32_t *list, uint32_t nlist)
{
    const vt_draw *d = &pass->draws[draw];
    uint32_t per = d->call.count;           // vertices per instance
    if (per == 0) return;
    for (uint32_t base = 0; base + per <= nlist; base += per) {
        const uint32_t *l = list + base;
        if (d->pipeline->d.topology == VITRA_TRIANGLE_STRIP) {
            for (uint32_t i = 0; i + 2 < per; i++) {
                if (i & 1) triangle(pass, draw, &verts[l[i + 1]], &verts[l[i]], &verts[l[i + 2]]);
                else triangle(pass, draw, &verts[l[i]], &verts[l[i + 1]], &verts[l[i + 2]]);
            }
        } else {
            for (uint32_t i = 0; i + 2 < per; i += 3) triangle(pass, draw, &verts[l[i]], &verts[l[i + 1]], &verts[l[i + 2]]);
        }
    }
}
