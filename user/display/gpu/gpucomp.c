// gpucomp.c - the window server's GPU compositor (Phase 25 U7), on Vitra's VirtIO-GPU 3D backend.
//
// vdisplay keeps drawing the windows and the wallpaper on the CPU into its back buffer (the
// scene), and the panels' content with the overlays (ghosts, the switcher, a drag icon) into a
// premultiplied top layer. Both are textures over that memory; only the rectangles that changed
// are sent. Each frame is drawn on the GPU into a texture that the display shows directly:
//
//   scene -> glass plates (blur and refraction of the scene, tint, rim) -> top layer
//
// The blur is a downsample of the scene and a few four-tap passes, at a quarter of the size for
// frosted glass and half for the liquid looks. Without a GPU, gc_init fails and vdisplay stays
// on its CPU compositor.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vitra.h"
#include "gc_quad_vsl.h"
#include "gc_glass_vsl.h"

#define GC_MAX_GLASS 32

typedef struct {
    float box[4];
    float corner, bevel, scale, card;
    float level, menubar, sat;
} gc_glass;

static struct {
    vitra_device *dev;
    vitra_texture *scene, *top, *out;
    vitra_texture *blur[2];
    int bw, bh, bdiv;           // blur buffer size and the factor it is smaller by
    vitra_sampler *linear, *nearest;
    vitra_pipeline *copy, *over, *glass;
    vitra_pipeline *tint;       // night colour: the output times a constant colour, or NULL
    float tint_rgb[3];
    vitra_buffer *corners;
    vitra_cmdlist *list;
    int w, h;
    gc_glass glass_list[GC_MAX_GLASS];
    int nglass;
    int blur_valid;
    int shown;                  // the display shows out
} gc;

static void gc_free_blur(void)
{
    for (int i = 0; i < 2; i++) {
        vitra_texture_destroy(gc.blur[i]);
        gc.blur[i] = NULL;
    }
}

void gc_shutdown(void)
{
    if (!gc.dev) return;
    vitra_texture_scanout(gc.dev, NULL);
    gc_free_blur();
    vitra_cmdlist_destroy(gc.list);
    vitra_pipeline_destroy(gc.copy);
    vitra_pipeline_destroy(gc.over);
    vitra_pipeline_destroy(gc.glass);
    vitra_pipeline_destroy(gc.tint);
    vitra_buffer_destroy(gc.corners);
    vitra_sampler_destroy(gc.linear);
    vitra_sampler_destroy(gc.nearest);
    vitra_texture_destroy(gc.scene);
    vitra_texture_destroy(gc.top);
    vitra_texture_destroy(gc.out);
    vitra_device_destroy(gc.dev);
    memset(&gc, 0, sizeof(gc));
}

static int make_pipeline(vitra_vertex_fn vs, vitra_fragment_fn fs, uint32_t nvar, uint32_t flags,
                         int blend, vitra_blend_factor src, vitra_pipeline **out)
{
    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = vs;
    pd.fragment_fn = fs;
    pd.nvaryings = nvar;
    pd.flags = flags;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 0};
    pd.buffers[0].stride = 8;
    pd.topology = VITRA_TRIANGLE_STRIP;
    pd.cull = VITRA_CULL_NONE;
    pd.samples = 1;
    if (blend) {
        pd.blend = 1;
        pd.src_color = src;
        pd.dst_color = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
        pd.src_alpha = VITRA_BLEND_ONE;
        pd.dst_alpha = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    }
    return vitra_pipeline_create(gc.dev, &pd, out) == VITRA_OK;
}

// scene and top are w x h pixels of 0xAARRGGBB; vdisplay keeps them alive until gc_shutdown.
// Returns 1 when the GPU shows the screen from now on, else 0 (nothing changed).
int gc_init(uint32_t *scene, uint32_t *top, int w, int h)
{
    if (gc.dev) gc_shutdown();
    if (getenv("VDISPLAY_GPU") && strcmp(getenv("VDISPLAY_GPU"), "0") == 0) return 0;
    vitra_device_desc dd = {sizeof(dd), 1, 0};
    if (vitra_device_create(&dd, &gc.dev) != VITRA_OK) return 0;
    if (!vitra_device_gpu(gc.dev)) {
        vitra_device_destroy(gc.dev);
        gc.dev = NULL;
        return 0;
    }
    gc.w = w;
    gc.h = h;
    vitra_texture_desc od = {sizeof(od), VITRA_FORMAT_BGRA8, w, h, 1, 1,
                             VITRA_TEXTURE_TARGET | VITRA_TEXTURE_SAMPLED | VITRA_TEXTURE_SCANOUT | VITRA_TEXTURE_GPU_ONLY};
    static const float corners[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    vitra_buffer_desc bd = {sizeof(bd), sizeof(corners), VITRA_BUFFER_VERTEX};
    vitra_sampler_desc ls = {sizeof(ls), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_CLAMP, VITRA_ADDRESS_CLAMP, 0, 0.0f, 0};
    vitra_sampler_desc ns = ls;
    ns.mag = ns.min = VITRA_FILTER_NEAREST;
    int ok = vitra_texture_create_external(gc.dev, VITRA_FORMAT_BGRA8, w, h, scene, &gc.scene) == VITRA_OK &&
             vitra_texture_create_external(gc.dev, VITRA_FORMAT_BGRA8, w, h, top, &gc.top) == VITRA_OK &&
             vitra_texture_create(gc.dev, &od, &gc.out) == VITRA_OK &&
             vitra_buffer_create(gc.dev, &bd, corners, &gc.corners) == VITRA_OK &&
             vitra_sampler_create(gc.dev, &ls, &gc.linear) == VITRA_OK &&
             vitra_sampler_create(gc.dev, &ns, &gc.nearest) == VITRA_OK &&
             vitra_cmdlist_create(gc.dev, &gc.list) == VITRA_OK &&
             make_pipeline(gc_quad_vsl_vs, gc_quad_vsl_fs, gc_quad_vsl_nvaryings, gc_quad_vsl_flags, 0,
                           VITRA_BLEND_ONE, &gc.copy) &&
             make_pipeline(gc_quad_vsl_vs, gc_quad_vsl_fs, gc_quad_vsl_nvaryings, gc_quad_vsl_flags, 1,
                           VITRA_BLEND_ONE, &gc.over) &&
             make_pipeline(gc_glass_vsl_vs, gc_glass_vsl_fs, gc_glass_vsl_nvaryings, gc_glass_vsl_flags, 1,
                           VITRA_BLEND_SRC_ALPHA, &gc.glass);
    if (!ok) {
        gc_shutdown();
        return 0;
    }
    // The display switches over after the first frame is drawn, so it never shows an empty texture
    return 1;
}

void gc_touch_scene(int x, int y, int w, int h) { if (gc.dev) vitra_texture_touch(gc.scene, x, y, w, h); }
void gc_touch_top(int x, int y, int w, int h) { if (gc.dev) vitra_texture_touch(gc.top, x, y, w, h); }

void gc_clear_glass(void) { gc.nglass = 0; }

// One glass plate: its box in pixels, corner radius, bevel, scale, and its look
void gc_add_glass(int x0, int y0, int x1, int y1, double corner, int bevel, int scale, int card, int level,
                  int menubar)
{
    if (gc.nglass >= GC_MAX_GLASS) return;
    gc_glass *g = &gc.glass_list[gc.nglass++];
    g->box[0] = (float)x0;
    g->box[1] = (float)y0;
    g->box[2] = (float)x1;
    g->box[3] = (float)y1;
    g->corner = (float)corner;
    g->bevel = (float)bevel;
    g->scale = (float)scale;
    g->card = card ? 1.0f : 0.0f;
    g->level = (float)level;
    g->menubar = menubar ? 1.0f : 0.0f;
    g->sat = 1.0f; // Lucid's glass is neutral: no saturation boost (glass.vsl no longer reads it)
}

// Night colour: every pixel shown is multiplied by (r, g, b), each 0..1; all 1 turns it off.
// Returns 0 if the pipeline could not be made (the screen then stays as it is).
int gc_set_tint(double r, double g, double b)
{
    if (!gc.dev) return 0;
    if (gc.tint && gc.tint_rgb[0] == (float)r && gc.tint_rgb[1] == (float)g && gc.tint_rgb[2] == (float)b) return 1;
    vitra_pipeline_destroy(gc.tint);
    gc.tint = NULL;
    gc.tint_rgb[0] = (float)r;
    gc.tint_rgb[1] = (float)g;
    gc.tint_rgb[2] = (float)b;
    if (r >= 1.0 && g >= 1.0 && b >= 1.0) return 1;
    // out = dst * constant: the shader's colour is multiplied by zero, so any texture will do
    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = gc_quad_vsl_vs;
    pd.fragment_fn = gc_quad_vsl_fs;
    pd.nvaryings = gc_quad_vsl_nvaryings;
    pd.flags = gc_quad_vsl_flags;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 0};
    pd.buffers[0].stride = 8;
    pd.topology = VITRA_TRIANGLE_STRIP;
    pd.cull = VITRA_CULL_NONE;
    pd.samples = 1;
    pd.blend = 1;
    pd.src_color = VITRA_BLEND_ZERO;
    pd.dst_color = VITRA_BLEND_CONSTANT;
    pd.src_alpha = VITRA_BLEND_ZERO;
    pd.dst_alpha = VITRA_BLEND_ONE;
    pd.blend_constant[0] = (float)r;
    pd.blend_constant[1] = (float)g;
    pd.blend_constant[2] = (float)b;
    pd.blend_constant[3] = 1.0f;
    return vitra_pipeline_create(gc.dev, &pd, &gc.tint) == VITRA_OK;
}

// The scene changed under some glass: blur it again on the next frame
void gc_blur_dirty(void) { gc.blur_valid = 0; }

static void quad(vitra_texture *src, vitra_sampler *s, float x0, float y0, float x1, float y1, int tw, int th,
                 float off)
{
    gc_quad_vsl_u_Quad u;
    memset(&u, 0, sizeof(u));
    u.dst = (vsl_v4){x0, y0, x1, y1};
    u.src = (vsl_v4){0.0f, 0.0f, 1.0f, 1.0f};
    u.off = (vsl_v4){off / (float)tw, off / (float)th, off > 0.0f ? 1.0f : 0.0f, 0.0f};
    vitra_cmd_set_uniforms(gc.list, 0, &u, sizeof(u));
    vitra_cmd_set_texture(gc.list, 0, src, s);
    vitra_cmd_draw(gc.list, 4, 1, 0, 0);
}

static void begin(vitra_texture *target, vitra_load load, vitra_pipeline *p, int w, int h)
{
    vitra_pass_desc pass;
    memset(&pass, 0, sizeof(pass));
    pass.struct_size = sizeof(pass);
    pass.color = target;
    pass.color_load = load;
    pass.color_store = VITRA_STORE_KEEP;
    vitra_cmd_begin_pass(gc.list, &pass);
    vitra_cmd_set_viewport(gc.list, 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f);
    vitra_cmd_set_pipeline(gc.list, p);
    vitra_cmd_set_vertex_buffer(gc.list, 0, gc.corners, 0);
}

static int ensure_blur(int level)
{
    int div = level >= 2 ? 2 : 4;
    if (gc.blur[0] && div == gc.bdiv) return 1;
    gc_free_blur();
    gc.bdiv = div;
    gc.bw = (gc.w + div - 1) / div;
    gc.bh = (gc.h + div - 1) / div;
    vitra_texture_desc d = {sizeof(d), VITRA_FORMAT_BGRA8, gc.bw, gc.bh, 1, 1,
                            VITRA_TEXTURE_TARGET | VITRA_TEXTURE_SAMPLED | VITRA_TEXTURE_GPU_ONLY};
    gc.blur_valid = 0;
    return vitra_texture_create(gc.dev, &d, &gc.blur[0]) == VITRA_OK &&
           vitra_texture_create(gc.dev, &d, &gc.blur[1]) == VITRA_OK;
}

// Draw the frame and show the rectangle that changed. flip: 1 if the display shows textures
// upside down. Returns 0 if the GPU failed (vdisplay then goes back to the CPU compositor).
int gc_frame(int x, int y, int w, int h, int flip)
{
    if (!gc.dev) return 0;
    float yt = flip ? -1.0f : 1.0f;     // clip y of the top of the screen
    int level = 0;
    for (int i = 0; i < gc.nglass; i++) {
        if ((int)gc.glass_list[i].level > level) level = (int)gc.glass_list[i].level;
    }
    vitra_cmd_reset(gc.list);
    int need_blur = 0;
    for (int i = 0; i < gc.nglass; i++) {
        if (gc.glass_list[i].level >= 1.0f) need_blur = 1;
    }
    if (need_blur) {
        if (!ensure_blur(level)) return 0;
        if (!gc.blur_valid) {
            // Downsample: four taps around each blur texel's footprint in the scene
            begin(gc.blur[0], VITRA_LOAD_DONT_CARE, gc.copy, gc.bw, gc.bh);
            quad(gc.scene, gc.linear, -1.0f, 1.0f, 1.0f, -1.0f, gc.w, gc.h, (float)gc.bdiv * 0.5f);
            vitra_cmd_end_pass(gc.list);
            int passes = level >= 2 ? 1 : 3;
            for (int i = 0; i < passes; i++) {
                vitra_texture *src = gc.blur[i & 1], *dst = gc.blur[(i + 1) & 1];
                begin(dst, VITRA_LOAD_DONT_CARE, gc.copy, gc.bw, gc.bh);
                quad(src, gc.linear, -1.0f, 1.0f, 1.0f, -1.0f, gc.bw, gc.bh, 1.5f + (float)i);
                vitra_cmd_end_pass(gc.list);
            }
            if (passes & 1) {
                // The result is in blur[1]: swap so blur[0] holds it
                vitra_texture *t = gc.blur[0];
                gc.blur[0] = gc.blur[1];
                gc.blur[1] = t;
            }
            gc.blur_valid = 1;
        }
    }

    // Only the rectangle that changed is drawn again: the rest of the output keeps the last
    // frame (until it is first shown, all of it is drawn)
    int whole = !gc.shown || (x <= 0 && y <= 0 && x + w >= gc.w && y + h >= gc.h);
    if (whole) {
        x = 0;
        y = 0;
        w = gc.w;
        h = gc.h;
    }
    int sy = flip ? gc.h - y - h : y;  // the rectangle in the output texture's rows
    begin(gc.out, whole ? VITRA_LOAD_DONT_CARE : VITRA_LOAD_KEEP, gc.copy, gc.w, gc.h);
    if (!whole) vitra_cmd_set_scissor(gc.list, x, sy, w, h);
    quad(gc.scene, gc.nearest, -1.0f, yt, 1.0f, -yt, gc.w, gc.h, 0.0f);
    if (gc.nglass > 0) {
        vitra_cmd_set_pipeline(gc.list, gc.glass);
        vitra_cmd_set_texture(gc.list, 0, gc.scene, gc.linear);
        vitra_cmd_set_texture(gc.list, 1, need_blur ? gc.blur[0] : gc.scene, gc.linear);
        for (int i = 0; i < gc.nglass; i++) {
            const gc_glass *g = &gc.glass_list[i];
            gc_glass_vsl_u_Glass u;
            u.box = (vsl_v4){g->box[0], g->box[1], g->box[2], g->box[3]};
            u.screen = (vsl_v4){(float)gc.w, (float)gc.h, 1.0f / (float)gc.w, 1.0f / (float)gc.h};
            u.shape = (vsl_v4){g->corner, g->bevel, g->scale, g->card};
            u.look = (vsl_v4){g->level, g->menubar, g->sat, yt};
            vitra_cmd_set_uniforms(gc.list, 0, &u, sizeof(u));
            vitra_cmd_draw(gc.list, 4, 1, 0, 0);
        }
    }
    vitra_cmd_set_pipeline(gc.list, gc.over);
    quad(gc.top, gc.nearest, -1.0f, yt, 1.0f, -yt, gc.w, gc.h, 0.0f);
    if (gc.tint) {
        vitra_cmd_set_pipeline(gc.list, gc.tint);
        quad(gc.top, gc.nearest, -1.0f, yt, 1.0f, -yt, gc.w, gc.h, 0.0f);
    }
    vitra_cmd_end_pass(gc.list);
    vitra_cmdlist *l = gc.list;
    if (vitra_submit(gc.dev, &l, 1, NULL) != VITRA_OK) return 0;

    if (!gc.shown) {
        if (vitra_texture_scanout(gc.dev, gc.out) != VITRA_OK) return 0;
        gc.shown = 1;
    }
    return vitra_texture_flush(gc.out, x, sy, w, h) == VITRA_OK;
}

// What the renderer is, for the log
const char *gc_renderer(void)
{
    static vitra_info_out info;
    if (!gc.dev) return "none";
    vitra_info(gc.dev, &info);
    return info.renderer ? info.renderer : "gpu";
}
