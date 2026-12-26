// vitra_gpu_test.c - Verifies Vitra's Virgl GPU backend against the software rasterizer.
// Compares clear, phong.vsl textured+lit quad (with depth, culling, blinn_spec helper),
// alpha blending, stencil test, 4x MSAA resolve, and tunnel.vsl + 640x480 benchmark.
#define _POSIX_C_SOURCE 200809L
#include "vitra.h"
#include "vitra_math.h"
#include "phong_vsl.h"
#include "tunnel_vsl.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures;
static const char *current;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("[TEST] vitra_gpu %s: FAIL (%s, line %d)\n", current, #cond, __LINE__); \
        failures++; \
        return; \
    } \
} while (0)

#define OK(call) CHECK((call) == VITRA_OK)

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static vitra_device *make_device(int want_sw)
{
    if (want_sw) setenv("VITRA_BACKEND", "sw", 1);
    else unsetenv("VITRA_BACKEND");
    vitra_device *dev = NULL;
    vitra_device_desc d = {0};
    d.struct_size = sizeof(d);
    if (vitra_device_create(&d, &dev) != VITRA_OK) return NULL;
    return dev;
}

static vitra_texture *make_tex(vitra_device *dev, vitra_format f, int w, int h, int samples, uint32_t usage)
{
    vitra_texture_desc d = {sizeof(d), f, w, h, 1, samples, usage};
    vitra_texture *t = NULL;
    if (vitra_texture_create(dev, &d, &t) != VITRA_OK) return NULL;
    return t;
}

static int compare_rgba(const uint32_t *a, const uint32_t *b, int w, int h, int tol, int max_bad, const char *label)
{
    int bad = 0;
    int maxd = 0;
    int bx = -1, by = -1;
    uint32_t pa = 0, pb = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t ca = a[(size_t)y * w + x];
            uint32_t cb = b[(size_t)y * w + x];
            int dmax = 0;
            for (int sh = 0; sh < 32; sh += 8) {
                int va = (int)((ca >> sh) & 0xffu);
                int vb = (int)((cb >> sh) & 0xffu);
                int d = abs(va - vb);
                if (d > dmax) dmax = d;
            }
            if (dmax > maxd) { maxd = dmax; bx = x; by = y; pa = ca; pb = cb; }
            if (dmax > tol) bad++;
        }
    }
    if (bad > max_bad) {
        printf("  diff %s: bad=%d/%d maxd=%d at (%d,%d) gpu=0x%08x sw=0x%08x\n",
               label, bad, w * h, maxd, bx, by, pa, pb);
        return 0;
    }
    return 1;
}

typedef struct { float px, py, pz, nx, ny, nz, u, v; } phong_vtx;
typedef struct { float px, py, pz, u, v; } tunnel_vtx;

static vitra_texture *make_checker_tex(vitra_device *dev, int w, int h)
{
    vitra_texture *t = make_tex(dev, VITRA_FORMAT_RGBA8, w, h, 1, VITRA_TEXTURE_SAMPLED);
    if (!t) return NULL;
    uint32_t *px = malloc((size_t)w * h * 4);
    if (!px) { vitra_texture_destroy(t); return NULL; }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int c = ((x / 8) ^ (y / 8)) & 1;
            px[(size_t)y * w + x] = c ? 0xff40a0f0u : 0xffe06030u; // ABGR (RGBA8 LE)
        }
    }
    vitra_texture_write(t, 0, 0, 0, w, h, px, 0);
    free(px);
    return t;
}

static void render_clear(vitra_device *dev, vitra_format fmt, int w, int h, const float rgba[4], uint32_t *out)
{
    vitra_texture *c = make_tex(dev, fmt, w, h, 1, VITRA_TEXTURE_TARGET);
    vitra_cmdlist *l = NULL;
    vitra_cmdlist_create(dev, &l);
    vitra_pass_desc p = {0};
    p.struct_size = sizeof(p);
    p.color = c;
    p.color_load = VITRA_LOAD_CLEAR;
    p.color_store = VITRA_STORE_KEEP;
    memcpy(p.clear_color, rgba, 16);
    vitra_cmd_begin_pass(l, &p);
    vitra_cmd_end_pass(l);
    vitra_submit(dev, &l, 1, NULL);
    vitra_texture_read(c, 0, 0, 0, w, h, out, 0);
    vitra_cmdlist_destroy(l);
    vitra_texture_destroy(c);
}

static void test_clear(vitra_device *gpu, vitra_device *sw)
{
    current = "clear";
    const int W = 64, H = 64;
    const float rgba[4] = {0.2f, 0.5f, 0.8f, 1.0f};
    uint32_t gbuf[W * H], sbuf[W * H];

    render_clear(gpu, VITRA_FORMAT_BGRA8, W, H, rgba, gbuf);
    render_clear(sw,  VITRA_FORMAT_BGRA8, W, H, rgba, sbuf);
    CHECK(compare_rgba(gbuf, sbuf, W, H, 1, 0, "clear BGRA8"));

    render_clear(gpu, VITRA_FORMAT_RGBA8, W, H, rgba, gbuf);
    render_clear(sw,  VITRA_FORMAT_RGBA8, W, H, rgba, sbuf);
    CHECK(compare_rgba(gbuf, sbuf, W, H, 1, 0, "clear RGBA8"));

    printf("[TEST] vitra_gpu clear: PASS\n");
}

static void render_phong_scene(vitra_device *dev, int w, int h, int samples, int do_blend, int do_stencil, uint32_t *out)
{
    static const phong_vtx verts[8] = {
        // Front quad (CCW when viewed from +Z, normal +Z)
        {-0.7f, -0.7f, 0.0f,  0.0f, 0.0f, 1.0f,  0.0f, 1.0f},
        { 0.7f, -0.7f, 0.0f,  0.0f, 0.0f, 1.0f,  1.0f, 1.0f},
        { 0.7f,  0.7f, 0.0f,  0.0f, 0.0f, 1.0f,  1.0f, 0.0f},
        {-0.7f,  0.7f, 0.0f,  0.0f, 0.0f, 1.0f,  0.0f, 0.0f},
        // Overlapping closer quad for depth/blend/stencil
        {-0.35f, -0.35f, 0.2f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f},
        { 0.35f, -0.35f, 0.2f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f},
        { 0.35f,  0.35f, 0.2f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f},
        {-0.35f,  0.35f, 0.2f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f},
    };
    static const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};

    vitra_texture *color = make_tex(dev, VITRA_FORMAT_BGRA8, w, h, samples, VITRA_TEXTURE_TARGET);
    vitra_texture *resolve = samples > 1 ? make_tex(dev, VITRA_FORMAT_BGRA8, w, h, 1, VITRA_TEXTURE_TARGET) : NULL;
    vitra_texture *depth = make_tex(dev, do_stencil ? VITRA_FORMAT_D24S8 : VITRA_FORMAT_D32F, w, h, samples, VITRA_TEXTURE_DEPTH);
    vitra_texture *tex = make_checker_tex(dev, 64, 64);

    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0.0f, 0.0f, 0.0f};
    vitra_sampler *smp = NULL;
    vitra_sampler_create(dev, &sd, &smp);

    vitra_buffer_desc vbd = {sizeof(vbd), sizeof(verts), VITRA_BUFFER_VERTEX};
    vitra_buffer_desc ibd = {sizeof(ibd), sizeof(idx), VITRA_BUFFER_INDEX};
    vitra_buffer *vb = NULL, *ib = NULL;
    vitra_buffer_create(dev, &vbd, verts, &vb);
    vitra_buffer_create(dev, &ibd, idx, &ib);

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = phong_vsl_vs;
    pd.fragment_fn = phong_vsl_fs;
    pd.nvaryings = phong_vsl_nvaryings;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.attributes[2] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 24};
    pd.buffers[0].stride = sizeof(phong_vtx);
    pd.topology = VITRA_TRIANGLES;
    pd.cull = VITRA_CULL_BACK;
    pd.front_face = VITRA_CCW;
    pd.depth_test = 1;
    pd.depth_write = 1;
    pd.depth_compare = VITRA_COMPARE_LESS;
    pd.samples = samples;

    vitra_pipeline *pipe_main = NULL;
    vitra_pipeline_create(dev, &pd, &pipe_main);

    vitra_pipeline *pipe_overlay = NULL;
    if (do_blend) {
        vitra_pipeline_desc bd = pd;
        bd.blend = 1;
        bd.color_op = VITRA_BLEND_ADD;
        bd.src_color = VITRA_BLEND_CONSTANT;
        bd.dst_color = VITRA_BLEND_ONE_MINUS_CONSTANT;
        bd.alpha_op = VITRA_BLEND_ADD;
        bd.src_alpha = VITRA_BLEND_ONE;
        bd.dst_alpha = VITRA_BLEND_ZERO;
        bd.blend_constant[0] = 0.5f; bd.blend_constant[1] = 0.5f; bd.blend_constant[2] = 0.5f; bd.blend_constant[3] = 0.5f;
        bd.depth_test = 0; bd.depth_write = 0;
        vitra_pipeline_create(dev, &bd, &pipe_overlay);
    }

    vitra_pipeline *pipe_st_write = NULL, *pipe_st_test = NULL;
    if (do_stencil) {
        vitra_pipeline_desc swd = pd;
        swd.stencil_test = 1;
        swd.stencil_front = (vitra_stencil_face){VITRA_COMPARE_ALWAYS, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP, VITRA_STENCIL_REPLACE};
        swd.stencil_back = swd.stencil_front;
        swd.stencil_read_mask = 0xff;
        swd.stencil_write_mask = 0xff;
        swd.write_mask = 0;
        swd.depth_write = 0;
        swd.depth_test = 0;
        vitra_pipeline_create(dev, &swd, &pipe_st_write);

        vitra_pipeline_desc std = pd;
        std.stencil_test = 1;
        std.stencil_front = (vitra_stencil_face){VITRA_COMPARE_EQUAL, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP};
        std.stencil_back = std.stencil_front;
        std.stencil_read_mask = 0xff;
        std.stencil_write_mask = 0;
        vitra_pipeline_create(dev, &std, &pipe_st_test);
    }

    vitra_mat4 model = vitra_mat4_identity();
    vitra_mat4 view = vitra_look_at(vitra_v3(0, 0, 2.2f), vitra_v3(0, 0, 0), vitra_v3(0, 1, 0));
    vitra_mat4 proj = vitra_perspective(1.0f, (float)w / (float)h, 0.1f, 20.0f);
    vitra_mat4 vp = vitra_mat4_mul(proj, view);
    phong_vsl_u_Scene u;
    memset(&u, 0, sizeof(u));
    memcpy(u.view_proj.m, vp.m, 64);
    memcpy(u.model.m, model.m, 64);
    u.light_dir = (vsl_v3){0.4f, 0.6f, 0.8f};
    u.ambient = 0.25f;
    u.eye_pos = (vsl_v3){0.0f, 0.0f, 2.2f};
    u.shininess = 24.0f;

    vitra_cmdlist *l = NULL;
    vitra_cmdlist_create(dev, &l);
    vitra_pass_desc p = {0};
    p.struct_size = sizeof(p);
    p.color = color;
    p.resolve = resolve;
    p.depth = depth;
    p.color_load = VITRA_LOAD_CLEAR;
    p.color_store = VITRA_STORE_KEEP;
    p.clear_color[0] = 0.08f; p.clear_color[1] = 0.1f; p.clear_color[2] = 0.16f; p.clear_color[3] = 1.0f;
    p.depth_load = VITRA_LOAD_CLEAR;
    p.clear_depth = 1.0f;
    p.clear_stencil = 0;

    vitra_cmd_begin_pass(l, &p);
    vitra_cmd_set_uniforms(l, 0, &u, sizeof(u));
    vitra_cmd_set_texture(l, 0, tex, smp);
    vitra_cmd_set_index_buffer(l, ib, 0, VITRA_INDEX_U16);
    if (do_stencil) {
        vitra_cmd_set_pipeline(l, pipe_st_write);
        vitra_cmd_set_stencil_ref(l, 1);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 4 * sizeof(phong_vtx));
        vitra_cmd_draw_indexed(l, 6, 1, 0, 0, 0);

        vitra_cmd_set_pipeline(l, pipe_st_test);
        vitra_cmd_set_stencil_ref(l, 1);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        vitra_cmd_draw_indexed(l, 6, 1, 0, 0, 0);
    } else {
        vitra_cmd_set_pipeline(l, pipe_main);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        vitra_cmd_draw_indexed(l, 6, 1, 0, 0, 0);
        if (do_blend) {
            vitra_cmd_set_pipeline(l, pipe_overlay);
            vitra_cmd_set_vertex_buffer(l, 0, vb, 4 * sizeof(phong_vtx));
            vitra_cmd_draw_indexed(l, 6, 1, 0, 0, 0);
        }
    }
    vitra_cmd_end_pass(l);
    vitra_submit(dev, &l, 1, NULL);

    vitra_texture_read(resolve ? resolve : color, 0, 0, 0, w, h, out, 0);

    vitra_cmdlist_destroy(l);
    if (pipe_st_test) vitra_pipeline_destroy(pipe_st_test);
    if (pipe_st_write) vitra_pipeline_destroy(pipe_st_write);
    if (pipe_overlay) vitra_pipeline_destroy(pipe_overlay);
    vitra_pipeline_destroy(pipe_main);
    vitra_buffer_destroy(ib);
    vitra_buffer_destroy(vb);
    vitra_sampler_destroy(smp);
    vitra_texture_destroy(tex);
    vitra_texture_destroy(depth);
    if (resolve) vitra_texture_destroy(resolve);
    vitra_texture_destroy(color);
}

static void test_phong_modes(vitra_device *gpu, vitra_device *sw)
{
    const int W = 128, H = 128;
    uint32_t *gbuf = malloc(W * H * 4);
    uint32_t *sbuf = malloc(W * H * 4);

    current = "phong";
    render_phong_scene(gpu, W, H, 1, 0, 0, gbuf);
    render_phong_scene(sw,  W, H, 1, 0, 0, sbuf);
    CHECK(compare_rgba(gbuf, sbuf, W, H, 8, 64, "phong"));
    printf("[TEST] vitra_gpu phong: PASS\n");

    current = "blend";
    render_phong_scene(gpu, W, H, 1, 1, 0, gbuf);
    render_phong_scene(sw,  W, H, 1, 1, 0, sbuf);
    CHECK(compare_rgba(gbuf, sbuf, W, H, 8, 64, "blend"));
    printf("[TEST] vitra_gpu blend: PASS\n");

    current = "stencil";
    render_phong_scene(gpu, W, H, 1, 0, 1, gbuf);
    render_phong_scene(sw,  W, H, 1, 0, 1, sbuf);
    CHECK(compare_rgba(gbuf, sbuf, W, H, 8, 96, "stencil"));
    printf("[TEST] vitra_gpu stencil: PASS\n");

    current = "msaa";
    render_phong_scene(gpu, W, H, 4, 0, 0, gbuf);
    render_phong_scene(sw,  W, H, 4, 0, 0, sbuf);
    CHECK(compare_rgba(gbuf, sbuf, W, H, 12, 384, "msaa4x"));
    printf("[TEST] vitra_gpu msaa: PASS\n");

    free(gbuf);
    free(sbuf);
}

static void render_tunnel_bench(vitra_device *dev, int w, int h, int frames, uint32_t *last_out, double *ms_per_frame)
{
    static const int SEGS = 24, RINGS = 16;
    int nv = (RINGS + 1) * (SEGS + 1);
    int ni = RINGS * SEGS * 6;
    tunnel_vtx *verts = malloc((size_t)nv * sizeof(tunnel_vtx));
    uint16_t *idx = malloc((size_t)ni * sizeof(uint16_t));
    for (int r = 0; r <= RINGS; r++) {
        float z = -0.5f - (float)r * 0.9f;
        for (int s = 0; s <= SEGS; s++) {
            float a = (float)s / (float)SEGS * 6.2831853f;
            tunnel_vtx *v = &verts[r * (SEGS + 1) + s];
            v->px = cosf(a) * 1.4f;
            v->py = sinf(a) * 1.4f;
            v->pz = z;
            v->u = (float)s / (float)SEGS * 4.0f;
            v->v = (float)r / (float)RINGS * 6.0f;
        }
    }
    int k = 0;
    for (int r = 0; r < RINGS; r++) {
        for (int s = 0; s < SEGS; s++) {
            uint16_t i0 = (uint16_t)(r * (SEGS + 1) + s);
            uint16_t i1 = (uint16_t)(i0 + 1);
            uint16_t i2 = (uint16_t)(i0 + (SEGS + 1));
            uint16_t i3 = (uint16_t)(i2 + 1);
            idx[k++] = i0; idx[k++] = i2; idx[k++] = i1;
            idx[k++] = i1; idx[k++] = i2; idx[k++] = i3;
        }
    }

    vitra_texture *color = make_tex(dev, VITRA_FORMAT_BGRA8, w, h, 1, VITRA_TEXTURE_TARGET);
    vitra_texture *depth = make_tex(dev, VITRA_FORMAT_D32F, w, h, 1, VITRA_TEXTURE_DEPTH);
    vitra_texture *wall = make_checker_tex(dev, 64, 64);
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0.0f, 0.0f, 0.0f};
    vitra_sampler *smp = NULL;
    vitra_sampler_create(dev, &sd, &smp);
    vitra_buffer_desc vbd = {sizeof(vbd), (size_t)nv * sizeof(tunnel_vtx), VITRA_BUFFER_VERTEX};
    vitra_buffer_desc ibd = {sizeof(ibd), (size_t)ni * sizeof(uint16_t), VITRA_BUFFER_INDEX};
    vitra_buffer *vb = NULL, *ib = NULL;
    vitra_buffer_create(dev, &vbd, verts, &vb);
    vitra_buffer_create(dev, &ibd, idx, &ib);

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = tunnel_vsl_vs;
    pd.fragment_fn = tunnel_vsl_fs;
    pd.nvaryings = tunnel_vsl_nvaryings;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 12};
    pd.buffers[0].stride = sizeof(tunnel_vtx);
    pd.topology = VITRA_TRIANGLES;
    pd.cull = VITRA_CULL_NONE;
    pd.depth_test = 1;
    pd.depth_write = 1;
    pd.depth_compare = VITRA_COMPARE_LESS;
    vitra_pipeline *pipe = NULL;
    vitra_pipeline_create(dev, &pd, &pipe);

    vitra_mat4 proj = vitra_perspective(1.2f, (float)w / (float)h, 0.1f, 30.0f);
    double t0 = now_ms();
    for (int f = 0; f < frames; f++) {
        tunnel_vsl_u_Tunnel u;
        memset(&u, 0, sizeof(u));
        memcpy(u.view_proj.m, proj.m, 64);
        u.time = 0.5f + (float)f * 0.1f;
        u.fog_dist = 14.0f;

        vitra_cmdlist *l = NULL;
        vitra_cmdlist_create(dev, &l);
        vitra_pass_desc p = {0};
        p.struct_size = sizeof(p);
        p.color = color;
        p.depth = depth;
        p.color_load = VITRA_LOAD_CLEAR;
        p.color_store = VITRA_STORE_KEEP;
        p.clear_color[0] = 0.05f; p.clear_color[1] = 0.06f; p.clear_color[2] = 0.14f; p.clear_color[3] = 1.0f;
        p.depth_load = VITRA_LOAD_CLEAR;
        p.clear_depth = 1.0f;
        vitra_cmd_begin_pass(l, &p);
        vitra_cmd_set_pipeline(l, pipe);
        vitra_cmd_set_uniforms(l, 0, &u, sizeof(u));
        vitra_cmd_set_texture(l, 0, wall, smp);
        vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
        vitra_cmd_set_index_buffer(l, ib, 0, VITRA_INDEX_U16);
        vitra_cmd_draw_indexed(l, (uint32_t)ni, 1, 0, 0, 0);
        vitra_cmd_end_pass(l);
        vitra_submit(dev, &l, 1, NULL);
        vitra_cmdlist_destroy(l);
    }
    *ms_per_frame = (now_ms() - t0) / (double)frames;
    if (last_out) vitra_texture_read(color, 0, 0, 0, w, h, last_out, 0);

    vitra_pipeline_destroy(pipe);
    vitra_buffer_destroy(ib);
    vitra_buffer_destroy(vb);
    vitra_sampler_destroy(smp);
    vitra_texture_destroy(wall);
    vitra_texture_destroy(depth);
    vitra_texture_destroy(color);
    free(idx);
    free(verts);
}

static void test_tunnel_bench(vitra_device *gpu, vitra_device *sw)
{
    current = "tunnel";
    const int W = 640, H = 480;
    uint32_t *gbuf = malloc((size_t)W * H * 4);
    uint32_t *sbuf = malloc((size_t)W * H * 4);
    double gms = 0.0, sms = 0.0;

    render_tunnel_bench(gpu, W, H, 1, gbuf, &gms);
    render_tunnel_bench(sw,  W, H, 1, sbuf, &sms);
    CHECK(compare_rgba(gbuf, sbuf, W, H, 16, 4000, "tunnel"));

    render_tunnel_bench(gpu, W, H, 5, NULL, &gms);
    render_tunnel_bench(sw,  W, H, 5, NULL, &sms);
    printf("[BENCH] vitra_gpu tunnel 640x480: virgl=%.2f ms/frame, sw=%.2f ms/frame (speedup=%.2fx)\n",
           gms, sms, gms > 0.0 ? sms / gms : 0.0);
    printf("[TEST] vitra_gpu tunnel: PASS\n");

    free(gbuf);
    free(sbuf);
}

int main(void)
{
    vitra_device *gpu = make_device(0);
    vitra_device *sw = make_device(1);
    if (!gpu || !sw) {
        printf("[TEST] vitra_gpu_test: FAIL (device create)\n");
        return 1;
    }
    vitra_info_out gi = {0}, si = {0};
    vitra_info(gpu, &gi);
    vitra_info(sw, &si);
    const char *ginfo = gi.renderer;
    const char *sinfo = si.renderer;
    printf("gpu info: %s\n", ginfo ? ginfo : "(null)");
    printf("sw  info: %s\n", sinfo ? sinfo : "(null)");
    if (!ginfo || !strstr(ginfo, "vitra virgl gpu")) {
        printf("[TEST] vitra_gpu_test: FAIL (expected virgl backend, got %s)\n", ginfo ? ginfo : "(null)");
        return 1;
    }
    if (!sinfo || !strstr(sinfo, "vitra software rasterizer")) {
        printf("[TEST] vitra_gpu_test: FAIL (expected sw backend, got %s)\n", sinfo ? sinfo : "(null)");
        return 1;
    }

    test_clear(gpu, sw);
    test_phong_modes(gpu, sw);
    test_tunnel_bench(gpu, sw);

    vitra_device_destroy(sw);
    vitra_device_destroy(gpu);
    if (failures) {
        printf("[TEST] vitra_gpu_test: FAIL (%d failures)\n", failures);
        return 1;
    }
    printf("[TEST] vitra_gpu_test: PASS\n");
    return 0;
}
