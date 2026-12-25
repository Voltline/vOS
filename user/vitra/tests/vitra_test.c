// vitra_test - Vitra's unit tests. `vitra_test` runs them all; `vitra_test NAME` runs one;
// `vitra_test window` opens a window, clears it, and keeps it on screen for the gui smoke test.
// Each test prints "[TEST] vitra NAME: PASS" or "... FAIL" with the reason.
#include "vitra.h"
#include "vitra_math.h"
#include "vos_display.h"
#include "phong_vsl.h"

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

// ===== V4, V5, V8 tests: blending, stencil, MSAA edge, texture sampling, async ordering, determinism =====

static void fs_rgba_const(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    (void)b;
    const float *c = (const float *)user;
    for (int l = 0; l < 4; l++) {
        if (!(q->mask & (1u << l))) continue;
        for (int ch = 0; ch < 4; ch++) out->color[ch][l] = c[ch];
    }
}

static void fs_sample(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    (void)user;
    float c[4][4];
    vitra_sample_quad(b->tex[0], b->smp[0], q->var[0], q->var[1], c);
    for (int l = 0; l < 4; l++) {
        if (!(q->mask & (1u << l))) continue;
        for (int ch = 0; ch < 4; ch++) out->color[ch][l] = c[l][ch];
    }
}

static void vs_quad_uv(void *user, const vitra_bindings *b, const float *const *a,
                       uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)user; (void)b; (void)vi; (void)ii;
    pos[0] = a[0][0]; pos[1] = a[0][1]; pos[2] = a[0][2]; pos[3] = 1.0f;
    var[0] = a[1][0]; var[1] = a[1][1];
}

static void test_blend(void)
{
    vitra_texture *t = target(VITRA_FORMAT_RGBA8, 32, 32, 1, VITRA_TEXTURE_TARGET);
    CHECK(t != NULL);
    static const float src[4] = {1.0f, 0.0f, 0.0f, 0.5f};
    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = vs; pd.fragment_fn = fs_rgba_const; pd.user = (void *)src;
    pd.topology = VITRA_TRIANGLE_STRIP; pd.cull = VITRA_CULL_NONE;
    pd.samples = 1; pd.nvaryings = 3;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.buffers[0].stride = sizeof(vtx);
    pd.blend = 1;
    pd.src_color = VITRA_BLEND_SRC_ALPHA; pd.dst_color = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.src_alpha = VITRA_BLEND_ONE; pd.dst_alpha = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.color_op = VITRA_BLEND_ADD; pd.alpha_op = VITRA_BLEND_ADD;
    pd.write_mask = VITRA_WRITE_ALL;
    vitra_pipeline *p_over = NULL;
    OK(vitra_pipeline_create(dev, &pd, &p_over));

    vtx v[4] = {V(-1, 1, 0, 0, 0, 0), V(-1, -1, 0, 0, 0, 0), V(1, 1, 0, 0, 0, 0), V(1, -1, 0, 0, 0, 0)};
    vitra_buffer *vb = NULL;
    vitra_buffer_desc bd = {sizeof(bd), sizeof(v), VITRA_BUFFER_VERTEX};
    OK(vitra_buffer_create(dev, &bd, v, &vb));

    // Blue background (0, 0, 1, 1) + 50% red src-over -> ~(128, 0, 128, 255)
    vitra_cmdlist *l = NULL;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_pass_desc pass = {
        .struct_size = sizeof(pass),
        .color = t,
        .color_load = VITRA_LOAD_CLEAR,
        .clear_color = {0.0f, 0.0f, 1.0f, 1.0f},
        .depth_load = VITRA_LOAD_CLEAR,
        .clear_depth = 1.0f,
    };
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_pipeline(l, p_over);
    vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
    vitra_cmd_draw(l, 4, 1, 0, 0);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));
    uint32_t px = 0;
    OK(vitra_texture_read(t, 0, 16, 16, 1, 1, &px, 0));
    int r = (int)(px & 0xff), g = (int)((px >> 8) & 0xff), b = (int)((px >> 16) & 0xff), a = (int)((px >> 24) & 0xff);
    CHECK(r >= 126 && r <= 130 && g == 0 && b >= 126 && b <= 130 && a == 255);

    // Constant blend + ADD op
    pd.src_color = VITRA_BLEND_CONSTANT; pd.dst_color = VITRA_BLEND_ONE;
    pd.color_op = VITRA_BLEND_ADD;
    pd.blend_constant[0] = 0.25f; pd.blend_constant[1] = 0.5f; pd.blend_constant[2] = 0.0f; pd.blend_constant[3] = 1.0f;
    vitra_pipeline *p_add = NULL;
    OK(vitra_pipeline_create(dev, &pd, &p_add));
    vitra_cmd_reset(l);
    pass.color_load = VITRA_LOAD_CLEAR;
    pass.clear_color[0] = 0.0f; pass.clear_color[1] = 0.25f; pass.clear_color[2] = 0.0f; pass.clear_color[3] = 1.0f;
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_pipeline(l, p_add);
    vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
    vitra_cmd_draw(l, 4, 1, 0, 0);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));
    OK(vitra_texture_read(t, 0, 16, 16, 1, 1, &px, 0));
    r = (int)(px & 0xff); g = (int)((px >> 8) & 0xff);
    CHECK(r >= 62 && r <= 66 && g >= 62 && g <= 66); // src=(1,0)*const(0.25,0.5) + dst(0,0.25)

    // Subtract op
    pd.src_color = VITRA_BLEND_ONE; pd.dst_color = VITRA_BLEND_ONE;
    pd.color_op = VITRA_BLEND_REVERSE_SUBTRACT;
    vitra_pipeline *p_rsub = NULL;
    OK(vitra_pipeline_create(dev, &pd, &p_rsub));
    vitra_cmd_reset(l);
    pass.clear_color[0] = 0.75f; pass.clear_color[1] = 0.5f; pass.clear_color[2] = 0.25f; pass.clear_color[3] = 1.0f;
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_pipeline(l, p_rsub);
    vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
    vitra_cmd_draw(l, 4, 1, 0, 0);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));
    OK(vitra_texture_read(t, 0, 16, 16, 1, 1, &px, 0));
    CHECK((int)(px & 0xff) == 0 && (int)((px >> 8) & 0xff) >= 126 && (int)((px >> 8) & 0xff) <= 130);

    vitra_cmdlist_destroy(l);
    vitra_buffer_destroy(vb);
    vitra_pipeline_destroy(p_over);
    vitra_pipeline_destroy(p_add);
    vitra_pipeline_destroy(p_rsub);
    vitra_texture_destroy(t);
}

static void test_stencil(void)
{
    vitra_texture *c = target(VITRA_FORMAT_BGRA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
    vitra_texture *ds = target(VITRA_FORMAT_D24S8, 64, 64, 1, VITRA_TEXTURE_DEPTH);
    CHECK(c && ds);

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = vs; pd.fragment_fn = fs;
    pd.topology = VITRA_TRIANGLE_STRIP; pd.cull = VITRA_CULL_NONE;
    pd.samples = 1; pd.nvaryings = 3;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.buffers[0].stride = sizeof(vtx);
    pd.write_mask = VITRA_WRITE_ALL;
    pd.stencil_test = 1;
    pd.stencil_read_mask = 0xff;
    pd.stencil_write_mask = 0xff;
    // Draw 1: always pass stencil, replace with ref=1
    pd.stencil_front = (vitra_stencil_face){VITRA_COMPARE_ALWAYS, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP, VITRA_STENCIL_REPLACE};
    pd.stencil_back = pd.stencil_front;
    vitra_pipeline *p_mark = NULL;
    OK(vitra_pipeline_create(dev, &pd, &p_mark));

    // Draw 2: draw only where stencil == 1
    pd.stencil_front = (vitra_stencil_face){VITRA_COMPARE_EQUAL, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP};
    pd.stencil_back = pd.stencil_front;
    vitra_pipeline *p_test = NULL;
    OK(vitra_pipeline_create(dev, &pd, &p_test));

    vtx mask_q[4] = {V(-0.5f, 0.5f, 0.5f, 0, 0, 1), V(-0.5f, -0.5f, 0.5f, 0, 0, 1),
                     V(0.5f, 0.5f, 0.5f, 0, 0, 1), V(0.5f, -0.5f, 0.5f, 0, 0, 1)};
    vtx full_q[4] = {V(-1, 1, 0.5f, 1, 0, 0), V(-1, -1, 0.5f, 1, 0, 0),
                     V(1, 1, 0.5f, 1, 0, 0), V(1, -1, 0.5f, 1, 0, 0)};
    vitra_buffer *vb_m = NULL, *vb_f = NULL;
    vitra_buffer_desc bd = {sizeof(bd), sizeof(mask_q), VITRA_BUFFER_VERTEX};
    OK(vitra_buffer_create(dev, &bd, mask_q, &vb_m));
    OK(vitra_buffer_create(dev, &bd, full_q, &vb_f));

    vitra_cmdlist *l = NULL;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_pass_desc pass = {
        .struct_size = sizeof(pass),
        .color = c,
        .color_load = VITRA_LOAD_CLEAR,
        .clear_color = {0, 0, 0, 1},
        .depth = ds,
        .depth_load = VITRA_LOAD_CLEAR,
        .clear_depth = 1.0f,
        .clear_stencil = 0,
    };
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_stencil_ref(l, 1);
    vitra_cmd_set_pipeline(l, p_mark);
    vitra_cmd_set_vertex_buffer(l, 0, vb_m, 0);
    vitra_cmd_draw(l, 4, 1, 0, 0);
    vitra_cmd_set_pipeline(l, p_test);
    vitra_cmd_set_vertex_buffer(l, 0, vb_f, 0);
    vitra_cmd_draw(l, 4, 1, 0, 0);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));

    CHECK((pixel(c, 32, 32) & 0xffffffu) == 0xff0000u); // inside stencil mask: red
    CHECK((pixel(c, 2, 2) & 0xffffffu) == 0x000000u);   // outside stencil mask: untouched black

    vitra_cmdlist_destroy(l);
    vitra_buffer_destroy(vb_m);
    vitra_buffer_destroy(vb_f);
    vitra_pipeline_destroy(p_mark);
    vitra_pipeline_destroy(p_test);
    vitra_texture_destroy(c);
    vitra_texture_destroy(ds);
}

static void test_msaa_edge(void)
{
    vitra_texture *ms = target(VITRA_FORMAT_BGRA8, 64, 64, 4, VITRA_TEXTURE_TARGET);
    vitra_texture *res = target(VITRA_FORMAT_BGRA8, 64, 64, 1, VITRA_TEXTURE_TARGET);
    CHECK(ms && res);

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = vs; pd.fragment_fn = fs;
    pd.topology = VITRA_TRIANGLES; pd.cull = VITRA_CULL_NONE;
    pd.samples = 4; pd.nvaryings = 3;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.buffers[0].stride = sizeof(vtx);
    vitra_pipeline *p = NULL;
    OK(vitra_pipeline_create(dev, &pd, &p));

    // Slightly tilted diagonal triangle cutting across pixels.
    vtx tri[3] = {V(-0.9f, -0.9f, 0.5f, 1, 1, 1), V(0.85f, -0.7f, 0.5f, 1, 1, 1), V(-0.1f, 0.9f, 0.5f, 1, 1, 1)};
    vitra_buffer *vb = NULL;
    vitra_buffer_desc bd = {sizeof(bd), sizeof(tri), VITRA_BUFFER_VERTEX};
    OK(vitra_buffer_create(dev, &bd, tri, &vb));

    vitra_cmdlist *l = NULL;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_pass_desc pass = {
        .struct_size = sizeof(pass),
        .color = ms,
        .color_load = VITRA_LOAD_CLEAR,
        .clear_color = {0, 0, 0, 1},
        .resolve = res,
        .depth_load = VITRA_LOAD_CLEAR,
        .clear_depth = 1.0f,
    };
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_pipeline(l, p);
    vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
    vitra_cmd_draw(l, 3, 1, 0, 0);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));

    int partial = 0;
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 64; x++) {
            uint32_t r = (pixel(res, x, y) >> 16) & 0xffu;
            if (r > 0 && r < 255) partial++;
        }
    }
    CHECK(partial > 10); // True 4x MSAA produces intermediate edge values (64/128/191).

    vitra_cmdlist_destroy(l);
    vitra_buffer_destroy(vb);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(ms);
    vitra_texture_destroy(res);
}

static void test_tex_address(void)
{
    vitra_texture *tex = NULL;
    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, 2, 1, 1, 1, VITRA_TEXTURE_SAMPLED};
    uint8_t px[8] = {255, 0, 0, 255,   0, 0, 255, 255}; // texel 0 = red, texel 1 = blue
    OK(vitra_texture_create(dev, &td, &tex));
    OK(vitra_texture_write(tex, 0, 0, 0, 2, 1, px, 8));

    float u[4] = {-0.25f, 1.25f, 1.75f, 2.25f}, v[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    float out[4][4];
    vitra_sampler *s_rep = NULL, *s_clp = NULL, *s_mir = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0, 0, 0};
    OK(vitra_sampler_create(dev, &sd, &s_rep));
    sd.u = VITRA_ADDRESS_CLAMP; sd.v = VITRA_ADDRESS_CLAMP;
    OK(vitra_sampler_create(dev, &sd, &s_clp));
    sd.u = VITRA_ADDRESS_MIRROR; sd.v = VITRA_ADDRESS_MIRROR;
    OK(vitra_sampler_create(dev, &sd, &s_mir));

    vitra_sample_quad(tex, s_rep, u, v, out);
    CHECK(out[0][2] > 0.9f && out[1][0] > 0.9f); // repeat: -0.25 -> 0.75 (blue), 1.25 -> 0.25 (red)
    vitra_sample_quad(tex, s_clp, u, v, out);
    CHECK(out[0][0] > 0.9f && out[1][2] > 0.9f); // clamp: -0.25 -> 0 (red), 1.25 -> 1 (blue)
    vitra_sample_quad(tex, s_mir, u, v, out);
    CHECK(out[0][0] > 0.9f && out[1][2] > 0.9f && out[2][0] > 0.9f); // mirror: -0.25->0.25(red), 1.25->0.75(blue), 1.75->0.25(red)

    vitra_sampler_destroy(s_rep);
    vitra_sampler_destroy(s_clp);
    vitra_sampler_destroy(s_mir);
    vitra_texture_destroy(tex);
}

static void test_tex_filter(void)
{
    vitra_texture *tex = NULL;
    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, 2, 1, 1, 1, VITRA_TEXTURE_SAMPLED};
    uint8_t px[8] = {0, 0, 0, 255,   255, 255, 255, 255};
    OK(vitra_texture_create(dev, &td, &tex));
    OK(vitra_texture_write(tex, 0, 0, 0, 2, 1, px, 8));

    float u[4] = {0.5f, 0.5f, 0.5f, 0.5f}, v[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    float out[4][4];
    vitra_sampler *s_lin = NULL, *s_near = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_CLAMP, VITRA_ADDRESS_CLAMP, 0, 0, 0};
    OK(vitra_sampler_create(dev, &sd, &s_lin));
    sd.mag = VITRA_FILTER_NEAREST; sd.min = VITRA_FILTER_NEAREST;
    OK(vitra_sampler_create(dev, &sd, &s_near));

    vitra_sample_quad(tex, s_lin, u, v, out);
    CHECK(out[0][0] > 0.48f && out[0][0] < 0.52f); // exact midpoint between 0 and 1
    vitra_sample_quad(tex, s_near, u, v, out);
    CHECK(out[0][0] > 0.99f || out[0][0] < 0.01f); // sharp nearest texel

    vitra_sampler_destroy(s_lin);
    vitra_sampler_destroy(s_near);
    vitra_texture_destroy(tex);
}

static void test_tex_mipmap(void)
{
    vitra_texture *tex = NULL;
    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, 4, 4, 3, 1, VITRA_TEXTURE_SAMPLED};
    OK(vitra_texture_create(dev, &td, &tex));
    uint8_t l0[4 * 4 * 4], l1[2 * 2 * 4], l2[4];
    for (int i = 0; i < 16; i++) { l0[i * 4] = 255; l0[i * 4 + 1] = 0; l0[i * 4 + 2] = 0; l0[i * 4 + 3] = 255; }   // red
    for (int i = 0; i < 4; i++)  { l1[i * 4] = 0; l1[i * 4 + 1] = 255; l1[i * 4 + 2] = 0; l1[i * 4 + 3] = 255; }   // green
    l2[0] = 0; l2[1] = 0; l2[2] = 255; l2[3] = 255;                                                                  // blue
    OK(vitra_texture_write(tex, 0, 0, 0, 4, 4, l0, 16));
    OK(vitra_texture_write(tex, 1, 0, 0, 2, 2, l1, 8));
    OK(vitra_texture_write(tex, 2, 0, 0, 1, 1, l2, 4));

    vitra_sampler *s_near = NULL, *s_tri = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_CLAMP, VITRA_ADDRESS_CLAMP, 0, 0, 0};
    OK(vitra_sampler_create(dev, &sd, &s_near));
    sd.mip = VITRA_FILTER_LINEAR;
    OK(vitra_sampler_create(dev, &sd, &s_tri));

    // Step 0.5 u = 2 texels at level 0 -> LOD = log2(2) = 1.0 (green)
    float u1[4] = {0.0f, 0.5f, 0.0f, 0.5f}, v1[4] = {0.0f, 0.0f, 0.5f, 0.5f};
    float out[4][4];
    vitra_sample_quad(tex, s_near, u1, v1, out);
    CHECK(out[0][1] > 0.9f && out[0][0] < 0.1f && out[0][2] < 0.1f);

    // Step 0.75 u = 3 texels at level 0 -> LOD = log2(3) ~= 1.585 (trilinear mix of green and blue)
    float u2[4] = {0.0f, 0.75f, 0.0f, 0.75f};
    vitra_sample_quad(tex, s_tri, u2, v1, out);
    CHECK(out[0][1] > 0.35f && out[0][1] < 0.48f && out[0][2] > 0.52f && out[0][2] < 0.65f);

    vitra_sampler_destroy(s_near);
    vitra_sampler_destroy(s_tri);
    vitra_texture_destroy(tex);
}

static void test_async_order(void)
{
    vitra_texture *t = target(VITRA_FORMAT_BGRA8, 16, 16, 1, VITRA_TEXTURE_TARGET);
    vitra_cmdlist *l1 = NULL, *l2 = NULL;
    vitra_fence *f = NULL;
    OK(vitra_cmdlist_create(dev, &l1));
    OK(vitra_cmdlist_create(dev, &l2));
    OK(vitra_fence_create(dev, &f));

    vitra_pass_desc p1 = {
        .struct_size = sizeof(p1),
        .color = t,
        .color_load = VITRA_LOAD_CLEAR,
        .clear_color = {1, 0, 0, 1},
        .depth_load = VITRA_LOAD_CLEAR,
        .clear_depth = 1.0f,
    };
    vitra_pass_desc p2 = {
        .struct_size = sizeof(p2),
        .color = t,
        .color_load = VITRA_LOAD_CLEAR,
        .clear_color = {0, 1, 0, 1},
        .depth_load = VITRA_LOAD_CLEAR,
        .clear_depth = 1.0f,
    };
    vitra_cmd_begin_pass(l1, &p1); vitra_cmd_end_pass(l1);
    vitra_cmd_begin_pass(l2, &p2); vitra_cmd_end_pass(l2);

    // Async red followed immediately by sync green: green MUST finish last.
    OK(vitra_submit(dev, &l1, 1, f));
    OK(vitra_submit(dev, &l2, 1, NULL));
    OK(vitra_fence_wait(f, 5000000000ULL));
    CHECK((pixel(t, 8, 8) & 0xffffffu) == 0x00ff00u);

    vitra_fence_destroy(f);
    vitra_cmdlist_destroy(l1);
    vitra_cmdlist_destroy(l2);
    vitra_texture_destroy(t);
}

static void test_ref_determinism(void)
{
    // Combined textured + blended + depth scene rendered with 1 worker vs 4 workers must match byte-for-byte.
    vitra_texture *tex = NULL;
    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, 8, 8, 4, 1, VITRA_TEXTURE_SAMPLED};
    uint8_t img[8 * 8 * 4];
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            int on = (x ^ y) & 1;
            int idx = (y * 8 + x) * 4;
            img[idx] = on ? 220 : 40; img[idx + 1] = on ? 180 : 90; img[idx + 2] = on ? 60 : 210; img[idx + 3] = 255;
        }
    }
    OK(vitra_texture_create(dev, &td, &tex));
    OK(vitra_texture_write(tex, 0, 0, 0, 8, 8, img, 8 * 4));
    OK(vitra_texture_generate_mips(tex));
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0, 0, 0};
    vitra_sampler *smp = NULL;
    OK(vitra_sampler_create(dev, &sd, &smp));

    float quad[20] = {
        -0.9f,  0.9f, 0.5f, 0.0f, 0.0f,
        -0.9f, -0.9f, 0.5f, 0.0f, 2.0f,
         0.9f,  0.9f, 0.5f, 2.0f, 0.0f,
         0.9f, -0.9f, 0.5f, 2.0f, 2.0f,
    };
    uint8_t out_buf[2][128 * 128 * 4];
    for (int run = 0; run < 2; run++) {
        vitra_device_desc dd = {sizeof(dd), run == 0 ? 1u : 4u, 0};
        vitra_device *d = NULL;
        OK(vitra_device_create(&dd, &d));
        vitra_texture *ct = NULL;
        vitra_texture_desc ctd = {sizeof(ctd), VITRA_FORMAT_RGBA8, 128, 128, 1, 1, VITRA_TEXTURE_TARGET};
        OK(vitra_texture_create(d, &ctd, &ct));
        vitra_buffer *vb = NULL;
        vitra_buffer_desc bd = {sizeof(bd), sizeof(quad), VITRA_BUFFER_VERTEX};
        OK(vitra_buffer_create(d, &bd, quad, &vb));
        vitra_pipeline_desc pd;
        memset(&pd, 0, sizeof(pd));
        pd.struct_size = sizeof(pd);
        pd.vertex_fn = vs_quad_uv; pd.fragment_fn = fs_sample;
        pd.topology = VITRA_TRIANGLE_STRIP; pd.cull = VITRA_CULL_NONE;
        pd.samples = 1; pd.nvaryings = 2;
        pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
        pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 12};
        pd.buffers[0].stride = sizeof(float) * 5;
        vitra_pipeline *p = NULL;
        OK(vitra_pipeline_create(d, &pd, &p));
        vitra_cmdlist *l = NULL;
        OK(vitra_cmdlist_create(d, &l));
        vitra_pass_desc pass = {
            .struct_size = sizeof(pass),
            .color = ct,
            .color_load = VITRA_LOAD_CLEAR,
            .clear_color = {0.1f, 0.1f, 0.15f, 1},
            .depth_load = VITRA_LOAD_CLEAR,
            .clear_depth = 1.0f,
        };
        vitra_cmd_begin_pass(l, &pass);
        vitra_cmd_set_pipeline(l, p);
        vitra_cmd_set_texture(l, 0, tex, smp);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        vitra_cmd_draw(l, 4, 1, 0, 0);
        vitra_cmd_end_pass(l);
        OK(vitra_submit(d, &l, 1, NULL));
        OK(vitra_texture_read(ct, 0, 0, 0, 128, 128, out_buf[run], 128 * 4));
        vitra_cmdlist_destroy(l);
        vitra_pipeline_destroy(p);
        vitra_buffer_destroy(vb);
        vitra_texture_destroy(ct);
        vitra_device_destroy(d);
    }
    CHECK(memcmp(out_buf[0], out_buf[1], sizeof(out_buf[0])) == 0);
    // Verify textured pixels differ from clear colour.
    CHECK(out_buf[0][(64 * 128 + 64) * 4 + 3] == 255 &&
          (out_buf[0][(64 * 128 + 64) * 4] != 26 || out_buf[0][(64 * 128 + 64) * 4 + 2] != 38));

    vitra_sampler_destroy(smp);
    vitra_texture_destroy(tex);
}

// Tolerance image checker (per channel +-tol, at most max_diff_frac of pixels differing).
// On failure writes a magenta-highlighted P6 PPM diff image to /tmp/vitra_diff_<name>.ppm.
static int check_image_tol(const char *name, const uint8_t *got, const uint8_t *ref,
                           int w, int h, int tol, double max_diff_frac)
{
    int bad = 0;
    for (int i = 0; i < w * h; i++) {
        int diff = 0;
        for (int c = 0; c < 4; c++) {
            int d = (int)got[i * 4 + c] - (int)ref[i * 4 + c];
            if (d < 0) d = -d;
            if (d > tol) { diff = 1; break; }
        }
        bad += diff;
    }
    int limit = (int)((double)(w * h) * max_diff_frac);
    if (bad <= limit) return 1;

    char path[128];
    snprintf(path, sizeof(path), "/tmp/vitra_diff_%s.ppm", name);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int i = 0; i < w * h; i++) {
            int diff = 0;
            for (int c = 0; c < 4; c++) {
                int d = (int)got[i * 4 + c] - (int)ref[i * 4 + c];
                if (d < 0) d = -d;
                if (d > tol) { diff = 1; break; }
            }
            uint8_t rgb[3];
            if (diff) {
                rgb[0] = 255; rgb[1] = 0; rgb[2] = 255;
            } else {
                rgb[0] = (uint8_t)(got[i * 4] / 2);
                rgb[1] = (uint8_t)(got[i * 4 + 1] / 2);
                rgb[2] = (uint8_t)(got[i * 4 + 2] / 2);
            }
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
    }
    printf("[TEST] vitra %s: image diff %d/%d pixels (limit %d, tol %d) -> %s\n",
           current, bad, w * h, limit, tol, path);
    return 0;
}

static void ref_blend_over(float dst[4], const float src[4])
{
    float ia = 1.0f - src[3];
    dst[0] = src[0] * src[3] + dst[0] * ia;
    dst[1] = src[1] * src[3] + dst[1] * ia;
    dst[2] = src[2] * src[3] + dst[2] * ia;
    dst[3] = src[3] + dst[3] * ia;
}

static void test_ref_blend_layers(void)
{
    enum { W = 64, H = 64 };
    vitra_texture *t = target(VITRA_FORMAT_RGBA8, W, H, 1, VITRA_TEXTURE_TARGET);
    CHECK(t != NULL);

    static const struct { int x0, y0, x1, y1; float c[4]; } layers[3] = {
        { 8,  8, 40, 40, {1.0f, 0.0f, 0.0f, 0.5f}},
        {24, 24, 56, 56, {0.0f, 1.0f, 0.0f, 0.5f}},
        {16, 32, 48, 60, {0.0f, 0.0f, 1.0f, 0.4f}},
    };

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = vs; pd.fragment_fn = fs_rgba_const;
    pd.topology = VITRA_TRIANGLE_STRIP; pd.cull = VITRA_CULL_NONE;
    pd.nvaryings = 3;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.buffers[0].stride = sizeof(vtx);
    pd.blend = 1;
    pd.src_color = VITRA_BLEND_SRC_ALPHA; pd.dst_color = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.src_alpha = VITRA_BLEND_ONE; pd.dst_alpha = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.color_op = VITRA_BLEND_ADD; pd.alpha_op = VITRA_BLEND_ADD;

    vitra_pipeline *pipes[3];
    vitra_buffer *vbs[3];
    for (int i = 0; i < 3; i++) {
        pd.user = (void *)layers[i].c;
        OK(vitra_pipeline_create(dev, &pd, &pipes[i]));
        float x0 = 2.0f * (float)layers[i].x0 / (float)W - 1.0f;
        float x1 = 2.0f * (float)layers[i].x1 / (float)W - 1.0f;
        float y0 = 1.0f - 2.0f * (float)layers[i].y0 / (float)H;
        float y1 = 1.0f - 2.0f * (float)layers[i].y1 / (float)H;
        vtx q[4] = {V(x0, y0, 0, 0, 0, 0), V(x0, y1, 0, 0, 0, 0), V(x1, y0, 0, 0, 0, 0), V(x1, y1, 0, 0, 0, 0)};
        vitra_buffer_desc bd = {sizeof(bd), sizeof(q), VITRA_BUFFER_VERTEX};
        OK(vitra_buffer_create(dev, &bd, q, &vbs[i]));
    }

    vitra_cmdlist *l = NULL;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_pass_desc pass = {
        .struct_size = sizeof(pass),
        .color = t,
        .color_load = VITRA_LOAD_CLEAR,
        .clear_color = {0.1f, 0.1f, 0.15f, 1.0f},
        .depth_load = VITRA_LOAD_CLEAR,
        .clear_depth = 1.0f,
    };
    vitra_cmd_begin_pass(l, &pass);
    for (int i = 0; i < 3; i++) {
        vitra_cmd_set_pipeline(l, pipes[i]);
        vitra_cmd_set_vertex_buffer(l, 0, vbs[i], 0);
        vitra_cmd_draw(l, 4, 1, 0, 0);
    }
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));

    uint8_t got[W * H * 4], ref[W * H * 4];
    OK(vitra_texture_read(t, 0, 0, 0, W, H, got, W * 4));
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float c[4] = {0.1f, 0.1f, 0.15f, 1.0f};
            for (int i = 0; i < 3; i++) {
                if (x >= layers[i].x0 && x < layers[i].x1 && y >= layers[i].y0 && y < layers[i].y1)
                    ref_blend_over(c, layers[i].c);
            }
            int idx = (y * W + x) * 4;
            for (int ch = 0; ch < 4; ch++) {
                int v = (int)(c[ch] * 255.0f + 0.5f);
                ref[idx + ch] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
        }
    }
    CHECK(check_image_tol("blend_layers", got, ref, W, H, 2, 0.001));

    vitra_cmdlist_destroy(l);
    for (int i = 0; i < 3; i++) { vitra_buffer_destroy(vbs[i]); vitra_pipeline_destroy(pipes[i]); }
    vitra_texture_destroy(t);
}

static void test_ref_msaa_edge(void)
{
    enum { W = 64, H = 64 };
    vitra_texture *ms = target(VITRA_FORMAT_RGBA8, W, H, 4, VITRA_TEXTURE_TARGET);
    vitra_texture *res = target(VITRA_FORMAT_RGBA8, W, H, 1, VITRA_TEXTURE_TARGET);
    CHECK(ms && res);

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = vs; pd.fragment_fn = fs;
    pd.topology = VITRA_TRIANGLES; pd.cull = VITRA_CULL_NONE;
    pd.samples = 4; pd.nvaryings = 3;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.buffers[0].stride = sizeof(vtx);
    vitra_pipeline *p = NULL;
    OK(vitra_pipeline_create(dev, &pd, &p));

    vtx tri[3] = {
        V(-0.85f, -0.75f, 0.5f, 1, 1, 1),
        V( 0.80f, -0.55f, 0.5f, 1, 1, 1),
        V(-0.15f,  0.85f, 0.5f, 1, 1, 1),
    };
    vitra_buffer *vb = NULL;
    vitra_buffer_desc bd = {sizeof(bd), sizeof(tri), VITRA_BUFFER_VERTEX};
    OK(vitra_buffer_create(dev, &bd, tri, &vb));

    vitra_cmdlist *l = NULL;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_pass_desc pass = {
        .struct_size = sizeof(pass),
        .color = ms,
        .color_load = VITRA_LOAD_CLEAR,
        .clear_color = {0, 0, 0, 1},
        .resolve = res,
        .depth_load = VITRA_LOAD_CLEAR,
        .clear_depth = 1.0f,
    };
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_pipeline(l, p);
    vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
    vitra_cmd_draw(l, 3, 1, 0, 0);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));

    uint8_t got[W * H * 4], ref[W * H * 4];
    OK(vitra_texture_read(res, 0, 0, 0, W, H, got, W * 4));

    // Analytical 28.4 reference rasterizer using the same top-left rule & 4x MSAA sample offsets.
    int32_t X[3], Y[3];
    for (int i = 0; i < 3; i++) {
        float wx = (tri[i].x * 0.5f + 0.5f) * (float)W;
        float wy = (0.5f - tri[i].y * 0.5f) * (float)H;
        X[i] = (int32_t)lrintf(wx * 16.0f);
        Y[i] = (int32_t)lrintf(wy * 16.0f);
    }
    int64_t area = (int64_t)(X[1] - X[0]) * (Y[2] - Y[0]) - (int64_t)(X[2] - X[0]) * (Y[1] - Y[0]);
    if (area < 0) {
        int32_t tx = X[1]; X[1] = X[2]; X[2] = tx;
        int32_t ty = Y[1]; Y[1] = Y[2]; Y[2] = ty;
    }
    int64_t ea[3], eb[3], ec[3];
    for (int i = 0; i < 3; i++) {
        int j = i, k = (i + 1) % 3;
        int64_t dx = X[k] - X[j], dy = Y[k] - Y[j];
        ea[i] = -dy;
        eb[i] = dx;
        ec[i] = dy * X[j] - dx * Y[j];
        int top_left = (dy == 0 && dx > 0) || dy < 0;
        if (!top_left) ec[i] -= 1;
    }
    static const int64_t ox[4] = {-2, 6, -6, 2}, oy[4] = {-6, -2, 2, 6};
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int cov = 0;
            for (int k = 0; k < 4; k++) {
                int64_t sx = (int64_t)x * 16 + 8 + ox[k];
                int64_t sy = (int64_t)y * 16 + 8 + oy[k];
                if (ea[0] * sx + eb[0] * sy + ec[0] >= 0 &&
                    ea[1] * sx + eb[1] * sy + ec[1] >= 0 &&
                    ea[2] * sx + eb[2] * sy + ec[2] >= 0) cov++;
            }
            uint8_t v = (uint8_t)((cov * 255 + 2) / 4);
            int idx = (y * W + x) * 4;
            ref[idx] = v; ref[idx + 1] = v; ref[idx + 2] = v; ref[idx + 3] = 255;
        }
    }
    CHECK(check_image_tol("msaa_edge", got, ref, W, H, 2, 0.001));

    vitra_cmdlist_destroy(l);
    vitra_buffer_destroy(vb);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(ms);
    vitra_texture_destroy(res);
}

static void sphere_vs(void *user, const vitra_bindings *b, const float *const *attrs,
                      uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)user; (void)vi; (void)ii;
    const vitra_mat4 *mvp = b->uniforms[0];
    vitra_vec4 p = {attrs[0][0], attrs[0][1], attrs[0][2], 1.0f};
    vitra_vec4 c = vitra_mat4_apply(*mvp, p);
    pos[0] = c.x; pos[1] = c.y; pos[2] = c.z; pos[3] = c.w;
    vitra_vec3 n = vitra_v3_normalize(vitra_v3(attrs[0][0], attrs[0][1], attrs[0][2]));
    vitra_vec3 l = vitra_v3_normalize(vitra_v3(0.5f, 0.7f, 0.8f));
    vitra_vec3 v = vitra_v3(0.0f, 0.0f, 1.0f);
    vitra_vec3 h = vitra_v3_normalize(vitra_v3_add(l, v));
    float diff = fmaxf(0.0f, vitra_v3_dot(n, l));
    float spec = powf(fmaxf(0.0f, vitra_v3_dot(n, h)), 32.0f) * 0.7f;
    var[0] = fminf(1.0f, 0.08f + 0.82f * diff + spec);
    var[1] = fminf(1.0f, 0.08f + 0.62f * diff + spec);
    var[2] = fminf(1.0f, 0.12f + 0.40f * diff + spec);
}

static void test_ref_sphere(void)
{
    enum { W = 64, H = 64, SEG = 24, RING = 16 };
    typedef struct { float x, y, z; } pos3;
    pos3 verts[(RING + 1) * (SEG + 1)];
    uint16_t idx[RING * SEG * 6];
    uint32_t nv = 0, ni = 0;
    for (int r = 0; r <= RING; r++) {
        float phi = 3.14159265f * (float)r / (float)RING;
        for (int s = 0; s <= SEG; s++) {
            float th = 2.0f * 3.14159265f * (float)s / (float)SEG;
            verts[nv++] = (pos3){sinf(phi) * cosf(th), cosf(phi), sinf(phi) * sinf(th)};
        }
    }
    for (int r = 0; r < RING; r++) {
        for (int s = 0; s < SEG; s++) {
            uint16_t a = (uint16_t)(r * (SEG + 1) + s);
            uint16_t b = (uint16_t)(a + SEG + 1);
            idx[ni++] = a; idx[ni++] = (uint16_t)(a + 1); idx[ni++] = b;
            idx[ni++] = (uint16_t)(a + 1); idx[ni++] = (uint16_t)(b + 1); idx[ni++] = b;
        }
    }
    vitra_mat4 view = vitra_look_at(vitra_v3(0, 0, 3.0f), vitra_v3(0, 0, 0), vitra_v3(0, 1, 0));
    vitra_mat4 mvp = vitra_mat4_mul(vitra_perspective(0.8f, 1.0f, 0.5f, 10.0f), view);

    uint8_t out[2][W * H * 4];
    for (int run = 0; run < 2; run++) {
        vitra_device_desc dd = {sizeof(dd), run == 0 ? 1u : 4u, 0};
        vitra_device *d = NULL;
        OK(vitra_device_create(&dd, &d));
        vitra_texture *ct = NULL, *dt = NULL;
        vitra_texture_desc ctd = {sizeof(ctd), VITRA_FORMAT_RGBA8, W, H, 1, 1, VITRA_TEXTURE_TARGET};
        vitra_texture_desc dtd = {sizeof(dtd), VITRA_FORMAT_D32F, W, H, 1, 1, VITRA_TEXTURE_DEPTH};
        OK(vitra_texture_create(d, &ctd, &ct));
        OK(vitra_texture_create(d, &dtd, &dt));
        vitra_buffer *vb = NULL, *ib = NULL;
        vitra_buffer_desc vbd = {sizeof(vbd), sizeof(verts), VITRA_BUFFER_VERTEX};
        vitra_buffer_desc ibd = {sizeof(ibd), sizeof(idx), VITRA_BUFFER_INDEX};
        OK(vitra_buffer_create(d, &vbd, verts, &vb));
        OK(vitra_buffer_create(d, &ibd, idx, &ib));
        vitra_pipeline_desc pd;
        memset(&pd, 0, sizeof(pd));
        pd.struct_size = sizeof(pd);
        pd.vertex_fn = sphere_vs; pd.fragment_fn = fs;
        pd.nvaryings = 3;
        pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
        pd.buffers[0].stride = sizeof(pos3);
        pd.cull = VITRA_CULL_BACK;
        pd.depth_test = pd.depth_write = 1;
        pd.depth_compare = VITRA_COMPARE_LESS;
        vitra_pipeline *p = NULL;
        OK(vitra_pipeline_create(d, &pd, &p));
        vitra_cmdlist *l = NULL;
        OK(vitra_cmdlist_create(d, &l));
        vitra_pass_desc pass = {
            .struct_size = sizeof(pass),
            .color = ct, .color_load = VITRA_LOAD_CLEAR, .clear_color = {0, 0, 0, 1},
            .depth = dt, .depth_load = VITRA_LOAD_CLEAR, .clear_depth = 1.0f,
        };
        vitra_cmd_begin_pass(l, &pass);
        vitra_cmd_set_pipeline(l, p);
        vitra_cmd_set_uniforms(l, 0, &mvp, sizeof(mvp));
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        vitra_cmd_set_index_buffer(l, ib, 0, VITRA_INDEX_U16);
        vitra_cmd_draw_indexed(l, ni, 1, 0, 0, 0);
        vitra_cmd_end_pass(l);
        OK(vitra_submit(d, &l, 1, NULL));
        OK(vitra_texture_read(ct, 0, 0, 0, W, H, out[run], W * 4));
        vitra_cmdlist_destroy(l);
        vitra_pipeline_destroy(p);
        vitra_buffer_destroy(vb);
        vitra_buffer_destroy(ib);
        vitra_texture_destroy(ct);
        vitra_texture_destroy(dt);
        vitra_device_destroy(d);
    }
    CHECK(check_image_tol("sphere", out[0], out[1], W, H, 0, 0.0));
    CHECK(out[0][0] == 0 && out[0][1] == 0 && out[0][2] == 0);
    // Lit upper-right side is brighter than shadow lower-left side.
    int lit = (22 * W + 40) * 4, shd = (42 * W + 22) * 4;
    CHECK(out[0][lit] > out[0][shd] + 60);
}

static void persp_plane_vs(void *user, const vitra_bindings *b, const float *const *attrs,
                           uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)user; (void)vi; (void)ii;
    const vitra_mat4 *mvp = b->uniforms[0];
    vitra_vec4 c = vitra_mat4_apply(*mvp, (vitra_vec4){attrs[0][0], attrs[0][1], attrs[0][2], 1.0f});
    pos[0] = c.x; pos[1] = c.y; pos[2] = c.z; pos[3] = c.w;
    var[0] = attrs[1][0];
    var[1] = attrs[1][1];
}

static void test_ref_mip_plane(void)
{
    enum { W = 64, H = 64 };
    vitra_texture *tex = NULL;
    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, 16, 16, 5, 1, VITRA_TEXTURE_SAMPLED};
    OK(vitra_texture_create(dev, &td, &tex));
    static const uint8_t level_rgb[5][4] = {
        {255, 0, 0, 255},     // L0 red
        {0, 255, 0, 255},     // L1 green
        {0, 0, 255, 255},     // L2 blue
        {255, 255, 255, 255}, // L3 white
        {255, 255, 255, 255}, // L4 white
    };
    for (int lv = 0; lv < 5; lv++) {
        int s = 16 >> lv;
        uint8_t buf[16 * 16 * 4];
        for (int i = 0; i < s * s; i++) memcpy(&buf[i * 4], level_rgb[lv], 4);
        OK(vitra_texture_write(tex, lv, 0, 0, s, s, buf, (size_t)s * 4));
    }
    vitra_sampler *smp = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0, 0, 0};
    OK(vitra_sampler_create(dev, &sd, &smp));

    float plane[20] = {
        -2.0f, -0.5f,  -1.0f, 0.0f, 0.0f,
         2.0f, -0.5f,  -1.0f, 2.0f, 0.0f,
        -2.0f, -0.5f, -24.0f, 0.0f, 24.0f,
         2.0f, -0.5f, -24.0f, 2.0f, 24.0f,
    };
    vitra_mat4 mvp = vitra_perspective(1.0f, 1.0f, 0.5f, 40.0f);
    uint8_t out[2][W * H * 4];
    for (int run = 0; run < 2; run++) {
        vitra_device_desc dd = {sizeof(dd), run == 0 ? 1u : 4u, 0};
        vitra_device *d = NULL;
        OK(vitra_device_create(&dd, &d));
        vitra_texture *ct = NULL;
        vitra_texture_desc ctd = {sizeof(ctd), VITRA_FORMAT_RGBA8, W, H, 1, 1, VITRA_TEXTURE_TARGET};
        OK(vitra_texture_create(d, &ctd, &ct));
        vitra_buffer *vb = NULL;
        vitra_buffer_desc bd = {sizeof(bd), sizeof(plane), VITRA_BUFFER_VERTEX};
        OK(vitra_buffer_create(d, &bd, plane, &vb));
        vitra_pipeline_desc pd;
        memset(&pd, 0, sizeof(pd));
        pd.struct_size = sizeof(pd);
        pd.vertex_fn = persp_plane_vs; pd.fragment_fn = fs_sample;
        pd.topology = VITRA_TRIANGLE_STRIP; pd.cull = VITRA_CULL_NONE;
        pd.nvaryings = 2;
        pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
        pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 12};
        pd.buffers[0].stride = sizeof(float) * 5;
        vitra_pipeline *p = NULL;
        OK(vitra_pipeline_create(d, &pd, &p));
        vitra_cmdlist *l = NULL;
        OK(vitra_cmdlist_create(d, &l));
        vitra_pass_desc pass = {
            .struct_size = sizeof(pass),
            .color = ct, .color_load = VITRA_LOAD_CLEAR, .clear_color = {0, 0, 0, 1},
            .depth_load = VITRA_LOAD_CLEAR, .clear_depth = 1.0f,
        };
        vitra_cmd_begin_pass(l, &pass);
        vitra_cmd_set_pipeline(l, p);
        vitra_cmd_set_uniforms(l, 0, &mvp, sizeof(mvp));
        vitra_cmd_set_texture(l, 0, tex, smp);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        vitra_cmd_draw(l, 4, 1, 0, 0);
        vitra_cmd_end_pass(l);
        OK(vitra_submit(d, &l, 1, NULL));
        OK(vitra_texture_read(ct, 0, 0, 0, W, H, out[run], W * 4));
        vitra_cmdlist_destroy(l);
        vitra_pipeline_destroy(p);
        vitra_buffer_destroy(vb);
        vitra_texture_destroy(ct);
        vitra_device_destroy(d);
    }
    CHECK(check_image_tol("mip_plane", out[0], out[1], W, H, 0, 0.0));
    int near_idx = (58 * W + 32) * 4;
    CHECK(out[0][near_idx] > 200 && out[0][near_idx + 1] < 20 && out[0][near_idx + 2] < 20);
    int far_idx = (35 * W + 32) * 4;
    // Far region on the tilted plane must select a higher mip level (green, blue, or white).
    CHECK(out[0][far_idx + 1] > 200 || out[0][far_idx + 2] > 200);

    vitra_sampler_destroy(smp);
    vitra_texture_destroy(tex);
}

static void test_early_flush(void)
{
    // 36 draws x 1024 triangles = 36,864 tris (> VT_BIN_FLUSH_TRIS 32,768) triggers mid-pass flush.
    enum { W = 64, H = 64, TRIS_PER_DRAW = 1024 };
    vitra_texture *c = target(VITRA_FORMAT_RGBA8, W, H, 1, VITRA_TEXTURE_TARGET);
    vitra_texture *d = target(VITRA_FORMAT_D32F, W, H, 1, VITRA_TEXTURE_DEPTH);
    CHECK(c && d);
    vitra_pipeline *p = pipeline(fs, NULL, VITRA_TRIANGLES, VITRA_CULL_NONE, 1);
    CHECK(p != NULL);

    vtx *many = malloc((size_t)TRIS_PER_DRAW * 3 * sizeof(vtx));
    CHECK(many != NULL);
    for (int i = 0; i < TRIS_PER_DRAW; i++) {
        // Small green triangles placed behind z=0.5 so they must be rejected even after flush.
        float fx = (float)(i % 32) * 0.05f - 0.8f;
        float fy = (float)(i / 32) * 0.05f - 0.8f;
        many[i * 3 + 0] = V(fx, fy, 0.8f, 0, 1, 0);
        many[i * 3 + 1] = V(fx + 0.04f, fy, 0.8f, 0, 1, 0);
        many[i * 3 + 2] = V(fx, fy + 0.04f, 0.8f, 0, 1, 0);
    }
    vtx blue_q[6] = {
        V(-1,  1, 0.5f, 0, 0, 1), V(-1, -1, 0.5f, 0, 0, 1), V( 1,  1, 0.5f, 0, 0, 1),
        V( 1,  1, 0.5f, 0, 0, 1), V(-1, -1, 0.5f, 0, 0, 1), V( 1, -1, 0.5f, 0, 0, 1),
    };
    vtx red_q[6] = {
        V(-0.5f,  0.5f, 0.2f, 1, 0, 0), V(-0.5f, -0.5f, 0.2f, 1, 0, 0), V( 0.5f,  0.5f, 0.2f, 1, 0, 0),
        V( 0.5f,  0.5f, 0.2f, 1, 0, 0), V(-0.5f, -0.5f, 0.2f, 1, 0, 0), V( 0.5f, -0.5f, 0.2f, 1, 0, 0),
    };
    vitra_buffer *vb_b = vbuf(blue_q, sizeof(blue_q));
    vitra_buffer *vb_m = vbuf(many, (size_t)TRIS_PER_DRAW * 3 * sizeof(vtx));
    vitra_buffer *vb_r = vbuf(red_q, sizeof(red_q));
    free(many);

    vitra_cmdlist *l = NULL;
    OK(vitra_cmdlist_create(dev, &l));
    vitra_pass_desc pass = {
        .struct_size = sizeof(pass),
        .color = c, .color_load = VITRA_LOAD_CLEAR, .clear_color = {0, 0, 0, 1},
        .depth = d, .depth_load = VITRA_LOAD_CLEAR, .clear_depth = 1.0f,
    };
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_pipeline(l, p);
    vitra_cmd_set_vertex_buffer(l, 0, vb_b, 0);
    vitra_cmd_draw(l, 6, 1, 0, 0);
    vitra_cmd_set_vertex_buffer(l, 0, vb_m, 0);
    for (int i = 0; i < 36; i++) vitra_cmd_draw(l, TRIS_PER_DRAW * 3, 1, 0, 0);
    vitra_cmd_set_vertex_buffer(l, 0, vb_r, 0);
    vitra_cmd_draw(l, 6, 1, 0, 0);
    vitra_cmd_end_pass(l);
    OK(vitra_submit(dev, &l, 1, NULL));

    uint32_t corner = 0, center = 0;
    OK(vitra_texture_read(c, 0, 4, 4, 1, 1, &corner, 0));
    OK(vitra_texture_read(c, 0, 32, 32, 1, 1, &center, 0));
    // RGBA8: corner = blue (0, 0, 255), center = red (255, 0, 0)
    CHECK((corner & 0xffffffu) == 0xff0000u);
    CHECK((center & 0xffffffu) == 0x0000ffu);

    vitra_cmdlist_destroy(l);
    vitra_buffer_destroy(vb_b);
    vitra_buffer_destroy(vb_m);
    vitra_buffer_destroy(vb_r);
    vitra_pipeline_destroy(p);
    vitra_texture_destroy(c);
    vitra_texture_destroy(d);
}

static void test_vsl_aot(void)
{
    // Tests AOT-compiled user/vitra/examples/phong.vsl (included via phong_vsl.h).
    enum { W = 64, H = 64 };
    vitra_texture *tex = NULL;
    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, 4, 4, 1, 1, VITRA_TEXTURE_SAMPLED};
    OK(vitra_texture_create(dev, &td, &tex));
    uint8_t img[4 * 4 * 4];
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            int on = (x ^ y) & 1;
            int idx = (y * 4 + x) * 4;
            img[idx] = on ? 220 : 120;
            img[idx + 1] = on ? 200 : 160;
            img[idx + 2] = on ? 100 : 220;
            img[idx + 3] = 255;
        }
    }
    OK(vitra_texture_write(tex, 0, 0, 0, 4, 4, img, 16));
    vitra_sampler *smp = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0, 0, 0};
    OK(vitra_sampler_create(dev, &sd, &smp));

    typedef struct { float px, py, pz, nx, ny, nz, u, v; } pvtx;
    static const pvtx quad[4] = {
        {-1.0f,  1.0f, 0.0f, 0, 0, 1, 0, 0},
        {-1.0f, -1.0f, 0.0f, 0, 0, 1, 0, 1},
        { 1.0f,  1.0f, 0.0f, 0, 0, 1, 1, 0},
        { 1.0f, -1.0f, 0.0f, 0, 0, 1, 1, 1},
    };
    phong_vsl_u_Scene scene;
    vitra_mat4 id = vitra_mat4_identity();
    memcpy(scene.view_proj.m, id.m, sizeof(scene.view_proj.m));
    memcpy(scene.model.m, id.m, sizeof(scene.model.m));
    scene.light_dir = (vsl_v3){0.0f, 0.0f, 1.0f};
    scene.ambient = 0.25f;
    scene.eye_pos = (vsl_v3){0.0f, 0.0f, 2.0f};
    scene.shininess = 16.0f;

    uint8_t out[2][W * H * 4];
    for (int run = 0; run < 2; run++) {
        vitra_device_desc dd = {sizeof(dd), run == 0 ? 1u : 4u, 0};
        vitra_device *d = NULL;
        OK(vitra_device_create(&dd, &d));
        vitra_texture *ct = NULL;
        vitra_texture_desc ctd = {sizeof(ctd), VITRA_FORMAT_RGBA8, W, H, 1, 1, VITRA_TEXTURE_TARGET};
        OK(vitra_texture_create(d, &ctd, &ct));
        vitra_buffer *vb = NULL;
        vitra_buffer_desc bd = {sizeof(bd), sizeof(quad), VITRA_BUFFER_VERTEX};
        OK(vitra_buffer_create(d, &bd, quad, &vb));
        vitra_pipeline_desc pd;
        memset(&pd, 0, sizeof(pd));
        pd.struct_size = sizeof(pd);
        pd.vertex_fn = phong_vsl_vs;
        pd.fragment_fn = phong_vsl_fs;
        pd.nvaryings = phong_vsl_nvaryings;
        pd.flags = phong_vsl_flags;
        pd.topology = VITRA_TRIANGLE_STRIP;
        pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
        pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
        pd.attributes[2] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 24};
        pd.buffers[0].stride = sizeof(pvtx);
        vitra_pipeline *p = NULL;
        OK(vitra_pipeline_create(d, &pd, &p));
        vitra_cmdlist *l = NULL;
        OK(vitra_cmdlist_create(d, &l));
        vitra_pass_desc pass = {
            .struct_size = sizeof(pass),
            .color = ct, .color_load = VITRA_LOAD_CLEAR, .clear_color = {0, 0, 0, 1},
            .depth_load = VITRA_LOAD_CLEAR, .clear_depth = 1.0f,
        };
        vitra_cmd_begin_pass(l, &pass);
        vitra_cmd_set_pipeline(l, p);
        vitra_cmd_set_uniforms(l, 0, &scene, sizeof(scene));
        vitra_cmd_set_texture(l, 0, tex, smp);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        vitra_cmd_draw(l, 4, 1, 0, 0);
        vitra_cmd_end_pass(l);
        OK(vitra_submit(d, &l, 1, NULL));
        OK(vitra_texture_read(ct, 0, 0, 0, W, H, out[run], W * 4));
        vitra_cmdlist_destroy(l);
        vitra_pipeline_destroy(p);
        vitra_buffer_destroy(vb);
        vitra_texture_destroy(ct);
        vitra_device_destroy(d);
    }
    CHECK(check_image_tol("vsl_aot", out[0], out[1], W, H, 0, 0.0));
    int mid = (32 * W + 32) * 4;
    CHECK(out[0][mid] > 100 && out[0][mid + 1] > 100 && out[0][mid + 2] > 100 && out[0][mid + 3] == 255);

    vitra_sampler_destroy(smp);
    vitra_texture_destroy(tex);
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
    {"blend", test_blend},
    {"stencil", test_stencil},
    {"msaa_edge", test_msaa_edge},
    {"tex_address", test_tex_address},
    {"tex_filter", test_tex_filter},
    {"tex_mipmap", test_tex_mipmap},
    {"async_order", test_async_order},
    {"ref_determinism", test_ref_determinism},
    {"ref_blend_layers", test_ref_blend_layers},
    {"ref_msaa_edge", test_ref_msaa_edge},
    {"ref_sphere", test_ref_sphere},
    {"ref_mip_plane", test_ref_mip_plane},
    {"early_flush", test_early_flush},
    {"vsl_aot", test_vsl_aot},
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
