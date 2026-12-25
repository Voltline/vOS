// vitra_test - Vitra's unit tests. `vitra_test` runs them all; `vitra_test NAME` runs one;
// `vitra_test window` opens a window, clears it, and keeps it on screen for the gui smoke test.
// Each test prints "[TEST] vitra NAME: PASS" or "... FAIL" with the reason.
#include "vitra.h"
#include "vitra_math.h"
#include "vos_display.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static vitra_device *dev;
static int failures;
static const char *current;

#define CHECK(cond) do { if (!(cond)) { printf("[TEST] vitra %s: FAIL (%s, line %d)\n", current, #cond, __LINE__); failures++; return; } } while (0)
#define OK(call) CHECK((call) == VITRA_OK)

static vitra_texture *target(vitra_format f, int w, int h, int samples, uint32_t usage)
{
    vitra_texture_desc d = {sizeof(d), f, w, h, 1, samples, usage};
    vitra_texture *t = NULL;
    if (vitra_texture_create(dev, &d, &t) != VITRA_OK) return NULL;
    return t;
}

// Clears colour (and depth) in one pass and submits it
static vitra_result clear(vitra_texture *color, vitra_texture *depth, vitra_texture *resolve, const float rgba[4], float z, uint32_t stencil)
{
    vitra_cmdlist *l;
    vitra_cmdlist_create(dev, &l);
    vitra_pass_desc p = {0};
    p.struct_size = sizeof(p);
    p.color = color;
    p.color_load = VITRA_LOAD_CLEAR;
    if (rgba) memcpy(p.clear_color, rgba, sizeof(p.clear_color));
    p.resolve = resolve;
    p.depth = depth;
    p.depth_load = VITRA_LOAD_CLEAR;
    p.clear_depth = z;
    p.clear_stencil = stencil;
    vitra_cmd_begin_pass(l, &p);
    vitra_cmd_end_pass(l);
    vitra_result r = vitra_submit(dev, &l, 1, NULL);
    vitra_cmdlist_destroy(l);
    return r;
}

static int all_equal(const uint32_t *px, size_t n, uint32_t want)
{
    for (size_t i = 0; i < n; i++) if (px[i] != want) return 0;
    return 1;
}

// ---- drawing helpers: vertices are x y z (clip space, w = 1) and r g b ----

typedef struct { float x, y, z, r, g, b; } vtx;

typedef struct {
    float dx;                   // added to x per instance
    int *count;                 // with count_fs: hits per pixel
    int width;
} shader_user;

static void vs(void *user, const vitra_bindings *b, const float *const *attrs, uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)b; (void)vi;
    const shader_user *u = user;
    pos[0] = attrs[0][0] + (u ? u->dx * (float)ii : 0.0f);
    pos[1] = attrs[0][1];
    pos[2] = attrs[0][2];
    pos[3] = 1.0f;
    var[0] = attrs[1][0];
    var[1] = attrs[1][1];
    var[2] = attrs[1][2];
}

static void fs(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    (void)user; (void)b;
    for (int lane = 0; lane < 4; lane++) {
        out->color[0][lane] = q->var[0][lane];
        out->color[1][lane] = q->var[1][lane];
        out->color[2][lane] = q->var[2][lane];
        out->color[3][lane] = 1.0f;
    }
}

static void count_fs(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    const shader_user *u = user;
    for (int lane = 0; lane < 4; lane++)
        if (q->mask & (1u << lane)) u->count[(int)q->y[lane] * u->width + (int)q->x[lane]]++;
    fs(NULL, b, q, out);
}

static vitra_pipeline *pipeline(vitra_fragment_fn f, shader_user *u, vitra_topology topo, vitra_cull cull, int depth)
{
    vitra_pipeline_desc d;
    memset(&d, 0, sizeof(d));
    d.struct_size = sizeof(d);
    d.vertex_fn = vs;
    d.fragment_fn = f;
    d.user = u;
    d.nvaryings = 3;
    d.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    d.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    d.buffers[0].stride = sizeof(vtx);
    d.topology = topo;
    d.cull = cull;
    d.depth_test = depth;
    d.depth_write = depth;
    d.depth_compare = VITRA_COMPARE_LESS;
    vitra_pipeline *p = NULL;
    vitra_pipeline_create(dev, &d, &p);
    return p;
}

static vitra_buffer *vbuf(const void *data, size_t size)
{
    vitra_buffer_desc d = {sizeof(d), size, VITRA_BUFFER_VERTEX | VITRA_BUFFER_INDEX};
    vitra_buffer *b = NULL;
    vitra_buffer_create(dev, &d, data, &b);
    return b;
}

typedef struct {
    vitra_pipeline *p;
    const vtx *v;
    uint32_t n;
    const uint16_t *idx;        // NULL: not indexed
    uint32_t instances;
    float viewport[4];          // w 0: the whole target
    int scissor[4];             // w 0: none
} draw_call;

// Clears to black (and depth to 1), then draws the calls in order
static vitra_result render(vitra_texture *color, vitra_texture *depth, const draw_call *calls, int ncalls)
{
    vitra_cmdlist *l;
    vitra_cmdlist_create(dev, &l);
    vitra_pass_desc p;
    memset(&p, 0, sizeof(p));
    p.struct_size = sizeof(p);
    p.color = color;
    p.color_load = VITRA_LOAD_CLEAR;
    p.clear_color[3] = 1.0f;
    p.depth = depth;
    p.depth_load = VITRA_LOAD_CLEAR;
    p.clear_depth = 1.0f;
    vitra_buffer *bufs[16] = {0};
    int nb = 0;
    vitra_cmd_begin_pass(l, &p);
    for (int i = 0; i < ncalls; i++) {
        const draw_call *c = &calls[i];
        vitra_cmd_set_pipeline(l, c->p);
        uint32_t nv = c->n;
        if (c->idx) { nv = 0; for (uint32_t k = 0; k < c->n; k++) if (c->idx[k] + 1u > nv) nv = c->idx[k] + 1u; }
        vitra_buffer *vb = bufs[nb++] = vbuf(c->v, sizeof(vtx) * nv);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        if (c->viewport[2] > 0) vitra_cmd_set_viewport(l, c->viewport[0], c->viewport[1], c->viewport[2], c->viewport[3], 0, 1);
        if (c->scissor[2] > 0) vitra_cmd_set_scissor(l, c->scissor[0], c->scissor[1], c->scissor[2], c->scissor[3]);
        if (c->idx) {
            vitra_buffer *ib = bufs[nb++] = vbuf(c->idx, 2 * c->n);
            vitra_cmd_set_index_buffer(l, ib, 0, VITRA_INDEX_U16);
            vitra_cmd_draw_indexed(l, c->n, c->instances, 0, 0, 0);
        } else {
            vitra_cmd_draw(l, c->n, c->instances, 0, 0);
        }
    }
    vitra_cmd_end_pass(l);
    vitra_result r = vitra_submit(dev, &l, 1, NULL);
    vitra_cmdlist_destroy(l);
    for (int i = 0; i < nb; i++) vitra_buffer_destroy(bufs[i]);
    return r;
}

static uint32_t pixel(vitra_texture *t, int x, int y)
{
    uint32_t px = 0;
    vitra_texture_read(t, 0, x, y, 1, 1, &px, 0);
    return px & 0xffffffu;
}

static vtx V(float x, float y, float z, float r, float g, float b) { return (vtx){x, y, z, r, g, b}; }

static void test_triangle(void)
{
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
    vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLES, VITRA_CULL_NONE, 0);
    CHECK(t && p);
    vtx v[3] = {V(-1, -1, 0, 1, 0, 0), V(1, -1, 0, 1, 0, 0), V(-1, 1, 0, 1, 0, 0)};
    draw_call c = {p, v, 3, NULL, 1, {0}, {0}};
    OK(render(t, NULL, &c, 1));
    // The lower-left half of the target, below the diagonal from (0, 0) to (64, 64)
    CHECK(pixel(t, 2, 61) == 0xff0000u && pixel(t, 20, 40) == 0xff0000u && pixel(t, 31, 32) == 0xff0000u);
    CHECK(pixel(t, 61, 2) == 0 && pixel(t, 40, 20) == 0 && pixel(t, 32, 31) == 0);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(t);
}

// A fan around an off-centre point covering the whole target: every pixel exactly once
static void test_fill_rule(void)
{
    enum { W = 150, H = 100 };
    int *count = calloc(W * H, sizeof(int));
    shader_user u = {0, count, W};
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, W, H, 1, VITRA_TEXTURE_TARGET);
    vitra_pipeline *p = pipeline(count_fs, &u, VITRA_TRIANGLES, VITRA_CULL_NONE, 0);
    CHECK(count && t && p);
    float ring[8][2] = {{-1, -1}, {0.13f, -1}, {1, -1}, {1, 0.37f}, {1, 1}, {-0.29f, 1}, {-1, 1}, {-1, -0.41f}};
    vtx v[24];
    for (int i = 0; i < 8; i++) {
        v[i * 3] = V(0.0731f, -0.1173f, 0, 1, 1, 1);
        v[i * 3 + 1] = V(ring[i][0], ring[i][1], 0, 1, 1, 1);
        v[i * 3 + 2] = V(ring[(i + 1) % 8][0], ring[(i + 1) % 8][1], 0, 1, 1, 1);
    }
    draw_call c = {p, v, 24, NULL, 1, {0}, {0}};
    OK(render(t, NULL, &c, 1));
    int bad = 0;
    for (int i = 0; i < W * H; i++) bad += count[i] != 1;
    free(count);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(t);
    CHECK(bad == 0);
}

static void test_depth(void)
{
    vitra_format fmts[2] = {VITRA_FORMAT_D32F, VITRA_FORMAT_D24S8};
    for (int k = 0; k < 2; k++) {
        vitra_texture *t = target(VITRA_FORMAT_BGRA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
        vitra_texture *z = target(fmts[k], 64, 64, 1, VITRA_TEXTURE_DEPTH);
        vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLES, VITRA_CULL_NONE, 1);
        CHECK(t && z && p);
        vtx near[3] = {V(-1, -1, 0.2f, 1, 0, 0), V(1, -1, 0.2f, 1, 0, 0), V(0, 1, 0.2f, 1, 0, 0)};
        vtx far[3] = {V(-1, 1, 0.8f, 0, 1, 0), V(-1, -1, 0.8f, 0, 1, 0), V(1, 1, 0.8f, 0, 1, 0)};
        draw_call c[2] = {{p, near, 3, NULL, 1, {0}, {0}}, {p, far, 3, NULL, 1, {0}, {0}}};
        OK(render(t, z, c, 2));
        CHECK(pixel(t, 32, 40) == 0xff0000u);   // both cover it; near wins though drawn first
        CHECK(pixel(t, 3, 5) == 0x00ff00u);     // only far
        vitra_pipeline_destroy(p);
        vitra_texture_destroy(t);
        vitra_texture_destroy(z);
    }
}

static void test_interpolation(void)
{
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 128, 16, 1, VITRA_TEXTURE_TARGET);
    vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLE_STRIP, VITRA_CULL_NONE, 0);
    CHECK(t && p);
    vtx v[4] = {V(-1, 1, 0, 0, 0, 0), V(-1, -1, 0, 0, 0, 0), V(1, 1, 0, 1, 0, 0), V(1, -1, 0, 1, 0, 0)};
    draw_call c = {p, v, 4, NULL, 1, {0}, {0}};
    OK(render(t, NULL, &c, 1));
    for (int x = 0; x < 128; x += 9) {
        int want = (int)((x + 0.5f) / 128.0f * 255.0f + 0.5f), got = (int)(pixel(t, x, 8) >> 16);
        CHECK(got >= want - 1 && got <= want + 1);
    }
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(t);
}

static void test_indexed_cull(void)
{
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
    vitra_pipeline *back = pipeline(fs, NULL, VITRA_TRIANGLES, VITRA_CULL_BACK, 0);
    CHECK(t && back);
    vtx v[4] = {V(-1, -1, 0, 0, 0, 1), V(1, -1, 0, 0, 0, 1), V(-1, 1, 0, 0, 0, 1), V(1, 1, 0, 0, 0, 1)};
    uint16_t ccw[6] = {0, 1, 2, 2, 1, 3}, cw[6] = {0, 2, 1, 2, 3, 1};
    draw_call c = {back, v, 6, ccw, 1, {0}, {0}};
    OK(render(t, NULL, &c, 1));
    CHECK(pixel(t, 1, 1) == 0x0000ffu && pixel(t, 62, 62) == 0x0000ffu);
    c.idx = cw;                                 // back faces: culled
    OK(render(t, NULL, &c, 1));
    CHECK(pixel(t, 1, 1) == 0 && pixel(t, 32, 32) == 0);
    vitra_pipeline_destroy(back);
    vitra_texture_destroy(t);
}

static void test_clip_near(void)
{
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
    vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLES, VITRA_CULL_NONE, 0);
    CHECK(t && p);
    // The top vertex is in front of the near plane (z < 0): the triangle loses its top half
    vtx v[3] = {V(-1, -1, 0.5f, 0, 1, 0), V(1, -1, 0.5f, 0, 1, 0), V(0, 1, -0.5f, 0, 1, 0)};
    draw_call c = {p, v, 3, NULL, 1, {0}, {0}};
    OK(render(t, NULL, &c, 1));
    CHECK(pixel(t, 32, 60) == 0x00ff00u && pixel(t, 32, 40) == 0x00ff00u);
    CHECK(pixel(t, 32, 20) == 0 && pixel(t, 32, 2) == 0);
    // Far outside the guard band in x: still drawn where it covers the target
    vtx big[3] = {V(-500, -1, 0, 0, 1, 0), V(500, -1, 0, 0, 1, 0), V(0, 1, 0, 0, 1, 0)};
    c.v = big;
    OK(render(t, NULL, &c, 1));
    CHECK(pixel(t, 0, 63) == 0x00ff00u && pixel(t, 63, 63) == 0x00ff00u && pixel(t, 32, 1) == 0x00ff00u);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(t);
}

static void test_instances(void)
{
    shader_user u = {0.5f, NULL, 0};
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 64, 16, 1, VITRA_TEXTURE_TARGET);
    vitra_pipeline *p = pipeline(fs, &u, VITRA_TRIANGLES, VITRA_CULL_NONE, 0);
    CHECK(t && p);
    vtx v[3] = {V(-1, -1, 0, 1, 1, 0), V(-0.75f, -1, 0, 1, 1, 0), V(-1, 1, 0, 1, 1, 0)};
    draw_call c = {p, v, 3, NULL, 4, {0}, {0}};
    OK(render(t, NULL, &c, 1));
    for (int i = 0; i < 4; i++) CHECK(pixel(t, i * 16 + 1, 12) == 0xffff00u && pixel(t, i * 16 + 10, 2) == 0);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(t);
}

static void test_viewport_scissor(void)
{
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
    vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLE_STRIP, VITRA_CULL_NONE, 0);
    CHECK(t && p);
    vtx v[4] = {V(-1, 1, 0, 1, 1, 1), V(-1, -1, 0, 1, 1, 1), V(1, 1, 0, 1, 1, 1), V(1, -1, 0, 1, 1, 1)};
    draw_call c = {p, v, 4, NULL, 1, {32, 0, 32, 64}, {0, 0, 64, 32}};
    OK(render(t, NULL, &c, 1));
    CHECK(pixel(t, 40, 10) == 0xffffffu && pixel(t, 63, 31) == 0xffffffu);
    CHECK(pixel(t, 31, 10) == 0 && pixel(t, 40, 32) == 0 && pixel(t, 10, 50) == 0);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(t);
}

// Many overlapping triangles with depth: the same bytes from 1 worker and from all
static uint32_t scene_hash(vitra_device *d)
{
    vitra_device *keep = dev;
    dev = d;
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 300, 200, 1, VITRA_TEXTURE_TARGET);
    vitra_texture *z = target(VITRA_FORMAT_D32F, 300, 200, 1, VITRA_TEXTURE_DEPTH);
    vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLES, VITRA_CULL_NONE, 1);
    vtx v[60];
    uint32_t seed = 12345;
    for (int i = 0; i < 60; i++) {
        float r[6];
        for (int k = 0; k < 6; k++) { seed = seed * 1103515245u + 12345u; r[k] = (float)((seed >> 8) & 0xffff) / 65535.0f; }
        v[i] = V(r[0] * 2.4f - 1.2f, r[1] * 2.4f - 1.2f, r[2], r[3], r[4], r[5]);
    }
    draw_call c = {p, v, 60, NULL, 1, {0}, {0}};
    uint32_t h = 2166136261u;
    if (render(t, z, &c, 1) == VITRA_OK) {
        uint8_t *px = malloc(300 * 200 * 4);
        vitra_texture_read(t, 0, 0, 0, 300, 200, px, 0);
        for (int i = 0; i < 300 * 200 * 4; i++) h = (h ^ px[i]) * 16777619u;
        free(px);
    }
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(t);
    vitra_texture_destroy(z);
    dev = keep;
    return h;
}

static void test_info(void)
{
    vitra_info_out info;
    vitra_info(dev, &info);
    CHECK(info.version == VITRA_VERSION && info.workers >= 1 && info.tile_size == 64 && info.renderer);
    printf("vitra: %s, %u workers, simd %u\n", info.renderer, info.workers, info.simd);
}

static void test_clear_bgra(void)
{
    // An odd size, so the right and bottom tiles are partial
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 131, 70, 1, VITRA_TEXTURE_TARGET);
    CHECK(t);
    float c[4] = {1.0f, 0.5f, 0.0f, 1.0f};
    OK(clear(t, NULL, NULL, c, 0, 0));
    uint32_t *px = malloc(131 * 70 * 4);
    OK(vitra_texture_read(t, 0, 0, 0, 131, 70, px, 0));
    CHECK(all_equal(px, 131 * 70, 0xffff8000u));
    free(px);
    vitra_texture_destroy(t);
}

static void test_clear_rgba(void)
{
    vitra_texture *t = target(VITRA_FORMAT_RGBA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
    CHECK(t);
    float c[4] = {0.2f, 0.4f, 0.6f, 0.8f};
    OK(clear(t, NULL, NULL, c, 0, 0));
    uint8_t px[4];
    OK(vitra_texture_read(t, 0, 63, 63, 1, 1, px, 0));
    CHECK(px[0] == 51 && px[1] == 102 && px[2] == 153 && px[3] == 204);
    vitra_texture_destroy(t);
}

static void test_clear_depth(void)
{
    vitra_texture *c = target(VITRA_FORMAT_BGRA8, 100, 100, 1, VITRA_TEXTURE_TARGET);
    vitra_texture *d = target(VITRA_FORMAT_D32F, 100, 100, 1, VITRA_TEXTURE_DEPTH);
    vitra_texture *s = target(VITRA_FORMAT_D24S8, 100, 100, 1, VITRA_TEXTURE_DEPTH);
    CHECK(c && d && s);
    float black[4] = {0, 0, 0, 1};
    OK(clear(c, d, NULL, black, 0.25f, 0));
    float z;
    OK(vitra_texture_read(d, 0, 99, 0, 1, 1, &z, 0));
    CHECK(z == 0.25f);
    OK(clear(c, s, NULL, black, 1.0f, 0x5a));
    uint32_t w;
    OK(vitra_texture_read(s, 0, 50, 99, 1, 1, &w, 0));
    CHECK(w == (0x5au << 24 | 0xffffffu));
    vitra_texture_destroy(c);
    vitra_texture_destroy(d);
    vitra_texture_destroy(s);
}

static void test_load_keep(void)
{
    // A second pass that keeps the colour leaves the first pass's pixels alone
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 80, 80, 1, VITRA_TEXTURE_TARGET);
    CHECK(t);
    float c[4] = {0, 1, 0, 1};
    OK(clear(t, NULL, NULL, c, 0, 0));
    vitra_cmdlist *l;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_pass_desc p;
    memset(&p, 0, sizeof(p));
    p.struct_size = sizeof(p);
    p.color = t;
    p.color_load = VITRA_LOAD_KEEP;
    vitra_cmd_begin_pass(l, &p);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));
    vitra_cmdlist_destroy(l);
    uint32_t px;
    OK(vitra_texture_read(t, 0, 79, 79, 1, 1, &px, 0));
    CHECK(px == 0xff00ff00u);
    vitra_texture_destroy(t);
}

static void test_msaa_resolve(void)
{
    vitra_texture *ms = target(VITRA_FORMAT_BGRA8, 70, 70, 4, VITRA_TEXTURE_TARGET);
    vitra_texture *one = target(VITRA_FORMAT_BGRA8, 70, 70, 1, VITRA_TEXTURE_TARGET);
    CHECK(ms && one);
    float c[4] = {0, 0, 1, 1};
    OK(clear(ms, NULL, one, c, 0, 0));
    uint32_t px;
    OK(vitra_texture_read(one, 0, 69, 69, 1, 1, &px, 0));
    CHECK(px == 0xff0000ffu);
    CHECK(vitra_texture_read(ms, 0, 0, 0, 1, 1, &px, 0) == VITRA_ERROR_INVALID);
    vitra_texture_destroy(ms);
    vitra_texture_destroy(one);
}

static void test_texture_mips(void)
{
    vitra_texture_desc d = {sizeof(d), VITRA_FORMAT_RGBA8, 4, 2, 0, 1, VITRA_TEXTURE_SAMPLED};
    vitra_texture *t;
    OK(vitra_texture_create(dev, &d, &t));
    uint8_t px[4 * 2 * 4];
    for (int i = 0; i < 8; i++) { px[i * 4] = (uint8_t)(i * 20); px[i * 4 + 1] = 100; px[i * 4 + 2] = 0; px[i * 4 + 3] = 255; }
    OK(vitra_texture_write(t, 0, 0, 0, 4, 2, px, 0));
    OK(vitra_texture_generate_mips(t));
    uint8_t m1[2 * 4], m2[4];
    OK(vitra_texture_read(t, 1, 0, 0, 2, 1, m1, 0));
    OK(vitra_texture_read(t, 2, 0, 0, 1, 1, m2, 0));
    // Level 1, texel 0: the average of texels 0, 1, 4, 5 (red 0, 20, 80, 100)
    CHECK(m1[0] == 50 && m1[1] == 100 && m1[4] == 90);
    CHECK(m2[0] == 70 && m2[3] == 255);
    CHECK(vitra_texture_write(t, 3, 0, 0, 1, 1, px, 0) == VITRA_ERROR_INVALID);   // only 3 levels
    vitra_texture_destroy(t);
}

static void test_cmd_errors(void)
{
    vitra_cmdlist *l;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_cmd_draw(l, 3, 1, 0, 0);          // outside a pass
    CHECK(vitra_submit(dev, &l, 1, NULL) == VITRA_ERROR_INVALID);
    vitra_cmd_reset(l);
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 8, 8, 1, VITRA_TEXTURE_SAMPLED);   // not a target
    vitra_pass_desc p;
    memset(&p, 0, sizeof(p));
    p.struct_size = sizeof(p);
    p.color = t;
    vitra_cmd_begin_pass(l, &p);
    vitra_cmd_end_pass(l);
    CHECK(vitra_submit(dev, &l, 1, NULL) == VITRA_ERROR_INVALID);
    vitra_cmd_reset(l);
    vitra_cmd_begin_pass(l, &p);            // left open
    CHECK(vitra_submit(dev, &l, 1, NULL) == VITRA_ERROR_INVALID);
    vitra_texture_destroy(t);
    vitra_cmdlist_destroy(l);
}

static void test_workers_same(void)
{
    // One worker and all workers give the same bytes
    vitra_device_desc one = {sizeof(one), 1, 0};
    vitra_device *d1;
    OK(vitra_device_create(&one, &d1));
    vitra_device *keep = dev;
    uint32_t *a = malloc(300 * 200 * 4), *b = malloc(300 * 200 * 4);
    float c[4] = {0.3f, 0.6f, 0.9f, 1.0f};
    for (int i = 0; i < 2; i++) {
        dev = i == 0 ? d1 : keep;
        vitra_texture *t = target(VITRA_FORMAT_BGRA8, 300, 200, 1, VITRA_TEXTURE_TARGET);
        clear(t, NULL, NULL, c, 0, 0);
        vitra_texture_read(t, 0, 0, 0, 300, 200, i == 0 ? a : b, 0);
        vitra_texture_destroy(t);
    }
    dev = keep;
    int same = memcmp(a, b, 300 * 200 * 4) == 0;
    free(a);
    free(b);
    uint32_t h1 = scene_hash(d1), hn = scene_hash(dev);
    vitra_device_destroy(d1);
    CHECK(same);
    CHECK(h1 == hn);
}

static void test_fence(void)
{
    vitra_fence *f;
    OK(vitra_fence_create(dev, &f));
    CHECK(vitra_fence_wait(f, 1000000) == VITRA_ERROR_TIMEOUT);
    vitra_cmdlist *l;
    OK(vitra_cmdlist_create(dev, &l));
    OK(vitra_submit(dev, &l, 1, f));
    OK(vitra_fence_wait(f, UINT64_MAX));
    CHECK(vitra_fence_signalled(f));
    vitra_fence_reset(f);
    CHECK(!vitra_fence_signalled(f));
    vitra_fence_destroy(f);
    vitra_cmdlist_destroy(l);
}

// A submit with a fence returns at once; queued submissions still run in order
static void test_async(void)
{
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 200, 150, 1, VITRA_TEXTURE_TARGET);
    vitra_fence *f;
    CHECK(t);
    OK(vitra_fence_create(dev, &f));
    vitra_cmdlist *first, *second;
    OK(vitra_cmdlist_create(dev, &first));
    OK(vitra_cmdlist_create(dev, &second));
    vitra_pass_desc p;
    memset(&p, 0, sizeof(p));
    p.struct_size = sizeof(p);
    p.color = t;
    p.color_load = VITRA_LOAD_CLEAR;
    p.clear_color[1] = 1.0f;            // green
    p.clear_color[3] = 1.0f;
    vitra_cmd_begin_pass(first, &p);
    vitra_cmd_end_pass(first);
    p.clear_color[1] = 0.0f;
    p.clear_color[2] = 1.0f;            // blue, drawn second
    vitra_cmd_begin_pass(second, &p);
    vitra_cmd_end_pass(second);
    vitra_cmdlist *both[2] = {first, second};
    OK(vitra_submit(dev, both, 2, f));
    OK(vitra_fence_wait(f, UINT64_MAX));
    uint32_t px;
    OK(vitra_texture_read(t, 0, 100, 75, 1, 1, &px, 0));
    CHECK(px == 0xff0000ffu);
    // An error reaches the caller through the fence
    vitra_cmd_reset(second);
    vitra_cmd_draw(second, 3, 1, 0, 0);     // outside a pass
    OK(vitra_submit(dev, &second, 1, f));
    CHECK(vitra_fence_wait(f, UINT64_MAX) == VITRA_ERROR_INVALID);
    vitra_cmdlist_destroy(first);
    vitra_cmdlist_destroy(second);
    vitra_fence_destroy(f);
    vitra_texture_destroy(t);
}

static void test_swapchain_offscreen(void)
{
    vitra_swapchain_desc d = {sizeof(d), VITRA_SURFACE_OFFSCREEN, NULL, 32, 16, 2};
    vitra_swapchain *sc;
    OK(vitra_swapchain_create(dev, &d, &sc));
    vitra_texture *a, *b, *c;
    OK(vitra_swapchain_acquire(sc, &a));
    OK(vitra_swapchain_present(sc));
    OK(vitra_swapchain_acquire(sc, &b));
    OK(vitra_swapchain_present(sc));
    OK(vitra_swapchain_acquire(sc, &c));
    CHECK(a != b && a == c);
    CHECK(vitra_texture_format(a) == VITRA_FORMAT_BGRA8);
    OK(vitra_swapchain_present(sc));
    CHECK(vitra_swapchain_present(sc) == VITRA_ERROR_INVALID);   // twice without acquire
    vitra_swapchain_destroy(sc);
}

static void test_math(void)
{
    vitra_mat4 p = vitra_perspective(1.0f, 1.5f, 0.5f, 10.0f);
    vitra_vec4 near = vitra_mat4_apply(p, (vitra_vec4){0, 0, -0.5f, 1});
    vitra_vec4 far = vitra_mat4_apply(p, (vitra_vec4){0, 0, -10.0f, 1});
    CHECK(fabsf(near.z / near.w) < 1e-6f && fabsf(far.z / far.w - 1.0f) < 1e-5f);
    vitra_mat4 r = vitra_mat4_mul(vitra_rotate(1.5707964f, 0, 0, 1), vitra_translate(1, 0, 0));
    vitra_vec4 v = vitra_mat4_apply(r, (vitra_vec4){0, 0, 0, 1});
    CHECK(fabsf(v.x) < 1e-6f && fabsf(v.y - 1.0f) < 1e-6f);
}

// Opens a window, clears it orange, and shows it for `seconds`
static int window_test(int seconds)
{
    vd_connection *c = vd_connect();
    if (!c) { printf("[TEST] vitra window: FAIL (no window server)\n"); return 1; }
    vd_window *w = vd_create_window(c, 320, 200, "Vitra");
    vitra_swapchain_desc d = {sizeof(d), VITRA_SURFACE_WINDOW, w, 0, 0, 0};
    vitra_swapchain *sc;
    if (!w || vitra_swapchain_create(dev, &d, &sc) != VITRA_OK) { printf("[TEST] vitra window: FAIL (swap chain)\n"); return 1; }
    float color[4] = {1.0f, 0.4f, 0.0f, 1.0f};   // 0xff6600
    vitra_texture *t;
    vitra_swapchain_acquire(sc, &t);
    (void)color;
    vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLES, VITRA_CULL_NONE, 0);
    vtx v[3] = {V(-0.8f, -0.8f, 0, 1, 0, 0), V(0.8f, -0.8f, 0, 0, 1, 0), V(0, 0.8f, 0, 0, 0, 1)};
    draw_call dc = {p, v, 3, NULL, 1, {0}, {0}};
    if (render(t, NULL, &dc, 1) != VITRA_OK || vitra_swapchain_present(sc) != VITRA_OK) {
        printf("[TEST] vitra window: FAIL (present)\n");
        return 1;
    }
    vd_event ev;
    int framed = 0;
    for (int i = 0; i < 50 && !framed; i++) {
        if (vd_next_event(c, &ev, 100) == 1 && ev.type == VD_FRAME) framed = 1;
    }
    printf(framed ? "VITRA WINDOW READY\n" : "[TEST] vitra window: FAIL (no frame)\n");
    fflush(stdout);
    for (int i = 0; i < seconds * 10; i++) vd_next_event(c, &ev, 100);
    vitra_swapchain_destroy(sc);
    vd_destroy_window(w);
    vd_disconnect(c);
    return framed ? 0 : 1;
}

static const struct { const char *name; void (*fn)(void); } tests[] = {
    {"info", test_info},
    {"clear_bgra", test_clear_bgra},
    {"clear_rgba", test_clear_rgba},
    {"clear_depth", test_clear_depth},
    {"load_keep", test_load_keep},
    {"msaa_resolve", test_msaa_resolve},
    {"texture_mips", test_texture_mips},
    {"cmd_errors", test_cmd_errors},
    {"workers_same", test_workers_same},
    {"fence", test_fence},
    {"async", test_async},
    {"swapchain_offscreen", test_swapchain_offscreen},
    {"math", test_math},
    {"triangle", test_triangle},
    {"fill_rule", test_fill_rule},
    {"depth", test_depth},
    {"interpolation", test_interpolation},
    {"indexed_cull", test_indexed_cull},
    {"clip_near", test_clip_near},
    {"instances", test_instances},
    {"viewport_scissor", test_viewport_scissor},
};

int main(int argc, char **argv)
{
    if (vitra_device_create(NULL, &dev) != VITRA_OK) { printf("[TEST] vitra: FAIL (no device)\n"); return 1; }
    if (argc > 1 && strcmp(argv[1], "window") == 0) return window_test(argc > 2 ? atoi(argv[2]) : 3);
    int ran = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        current = tests[i].name;
        int before = failures;
        tests[i].fn();
        if (failures == before) printf("[TEST] vitra %s: PASS\n", current);
        ran++;
    }
    vitra_device_destroy(dev);
    if (ran == 0) { printf("vitra_test: no test named %s\n", argv[1]); return 2; }
    if (argc == 1) printf(failures ? "[TEST] vitra_test: FAIL\n" : "[TEST] vitra_test: PASS\n");
    return failures ? 1 : 0;
}
