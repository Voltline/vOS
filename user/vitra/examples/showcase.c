// vitra_showcase - interactive Vitra showcase combining:
//   * AOT .vsl Blinn-Phong shader (phong_vsl.h) with trilinear mipmapped textures
//   * Stencil outline pass (D24S8)
//   * Orbiting alpha-blended translucent glass panels
//   * 4x MSAA enabled by default
// Controls: left-drag to orbit, scroll to zoom, M toggles 4x MSAA, S toggles stencil outline,
//           B toggles translucent panels.
// Usage: vitra_showcase [--seconds N] [--size WxH] [--no-msaa]
#include "vitra.h"
#include "vitra_math.h"
#include "vos_display.h"
#include "phong_vsl.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { float pos[3], normal[3], uv[2]; } svtx;
typedef struct { float pos[3]; } gvtx;

typedef struct {
    vitra_mat4 mvp;
    float color[4];
} flat_uniform;

static double now_sec(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static void flat_vs(void *user, const vitra_bindings *b, const float *const *attrs,
                    uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)user; (void)vi; (void)ii; (void)var;
    const flat_uniform *u = b->uniforms[0];
    vitra_vec4 c = vitra_mat4_apply(u->mvp, (vitra_vec4){attrs[0][0], attrs[0][1], attrs[0][2], 1.0f});
    pos[0] = c.x; pos[1] = c.y; pos[2] = c.z; pos[3] = c.w;
}

static void flat_fs(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    (void)user; (void)q;
    const flat_uniform *u = b->uniforms[0];
    for (int l = 0; l < 4; l++) {
        out->color[0][l] = u->color[0];
        out->color[1][l] = u->color[1];
        out->color[2][l] = u->color[2];
        out->color[3][l] = u->color[3];
    }
}

static void build_sphere(svtx *verts, uint16_t *idx, int segs, int rings, uint32_t *out_nv, uint32_t *out_ni)
{
    uint32_t nv = 0, ni = 0;
    for (int r = 0; r <= rings; r++) {
        float v = (float)r / (float)rings;
        float phi = 3.14159265f * v;
        for (int s = 0; s <= segs; s++) {
            float u = (float)s / (float)segs;
            float th = 2.0f * 3.14159265f * u;
            float x = sinf(phi) * cosf(th);
            float y = cosf(phi);
            float z = sinf(phi) * sinf(th);
            verts[nv++] = (svtx){{x, y, z}, {x, y, z}, {u * 4.0f, v * 2.0f}};
        }
    }
    for (int r = 0; r < rings; r++) {
        for (int s = 0; s < segs; s++) {
            uint16_t a = (uint16_t)(r * (segs + 1) + s);
            uint16_t b = (uint16_t)(a + segs + 1);
            idx[ni++] = a; idx[ni++] = (uint16_t)(a + 1); idx[ni++] = b;
            idx[ni++] = (uint16_t)(a + 1); idx[ni++] = (uint16_t)(b + 1); idx[ni++] = b;
        }
    }
    *out_nv = nv;
    *out_ni = ni;
}

static vitra_texture *make_sphere_texture(vitra_device *dev)
{
    enum { S = 64 };
    uint8_t px[S * S * 4];
    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            int cell = ((x / 8) ^ (y / 8)) & 1;
            int border = (x % 8 == 0) || (y % 8 == 0);
            int idx = (y * S + x) * 4;
            if (border) {
                px[idx] = 240; px[idx + 1] = 245; px[idx + 2] = 255; px[idx + 3] = 255;
            } else if (cell) {
                px[idx] = 52; px[idx + 1] = 148; px[idx + 2] = 235; px[idx + 3] = 255;
            } else {
                px[idx] = 225; px[idx + 1] = 115; px[idx + 2] = 68; px[idx + 3] = 255;
            }
        }
    }
    vitra_texture *t = NULL;
    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, S, S, 0, 1, VITRA_TEXTURE_SAMPLED};
    if (vitra_texture_create(dev, &td, &t) != VITRA_OK) return NULL;
    vitra_texture_write(t, 0, 0, 0, S, S, px, S * 4);
    vitra_texture_generate_mips(t);
    return t;
}

static bool make_pipelines(vitra_device *dev, int samples,
                           vitra_pipeline **p_sphere, vitra_pipeline **p_outline, vitra_pipeline **p_glass)
{
    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = phong_vsl_vs;
    pd.fragment_fn = phong_vsl_fs;
    pd.nvaryings = phong_vsl_nvaryings;
    pd.flags = phong_vsl_flags;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.attributes[2] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 24};
    pd.buffers[0].stride = sizeof(svtx);
    pd.cull = VITRA_CULL_BACK;
    pd.depth_test = pd.depth_write = 1;
    pd.depth_compare = VITRA_COMPARE_LESS;
    pd.stencil_test = 1;
    pd.stencil_read_mask = 0xff;
    pd.stencil_write_mask = 0xff;
    pd.stencil_front = (vitra_stencil_face){VITRA_COMPARE_ALWAYS, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP, VITRA_STENCIL_REPLACE};
    pd.stencil_back = pd.stencil_front;
    pd.samples = samples;
    if (vitra_pipeline_create(dev, &pd, p_sphere) != VITRA_OK) return false;

    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = flat_vs;
    pd.fragment_fn = flat_fs;
    pd.nvaryings = 0;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.buffers[0].stride = sizeof(svtx);
    pd.cull = VITRA_CULL_BACK;
    pd.depth_test = 1;
    pd.depth_write = 0;
    pd.depth_compare = VITRA_COMPARE_LESS;
    pd.stencil_test = 1;
    pd.stencil_read_mask = 0xff;
    pd.stencil_write_mask = 0x00;
    pd.stencil_front = (vitra_stencil_face){VITRA_COMPARE_NOT_EQUAL, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP, VITRA_STENCIL_KEEP};
    pd.stencil_back = pd.stencil_front;
    pd.samples = samples;
    if (vitra_pipeline_create(dev, &pd, p_outline) != VITRA_OK) return false;

    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = flat_vs;
    pd.fragment_fn = flat_fs;
    pd.nvaryings = 0;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.buffers[0].stride = sizeof(gvtx);
    pd.topology = VITRA_TRIANGLE_STRIP;
    pd.cull = VITRA_CULL_NONE;
    pd.depth_test = 1;
    pd.depth_write = 0;
    pd.depth_compare = VITRA_COMPARE_LESS;
    pd.blend = 1;
    pd.src_color = VITRA_BLEND_SRC_ALPHA;
    pd.dst_color = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.src_alpha = VITRA_BLEND_ONE;
    pd.dst_alpha = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.color_op = VITRA_BLEND_ADD;
    pd.alpha_op = VITRA_BLEND_ADD;
    pd.samples = samples;
    return vitra_pipeline_create(dev, &pd, p_glass) == VITRA_OK;
}

static vitra_mat4 mat4_scale(float s)
{
    vitra_mat4 m = vitra_mat4_identity();
    m.m[0] = s; m.m[5] = s; m.m[10] = s;
    return m;
}

int main(int argc, char **argv)
{
    int seconds = -1, width = 720, height = 540;
    bool msaa = true, show_outline = true, show_glass = true;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &width, &height);
        else if (!strcmp(argv[i], "--no-msaa")) msaa = false;
        else { fprintf(stderr, "usage: vitra_showcase [--seconds N] [--size WxH] [--no-msaa]\n"); return 2; }
    }

    vd_connection *conn = vd_connect();
    if (!conn) { fprintf(stderr, "vitra_showcase: no window server\n"); return 1; }
    vd_window *win = vd_create_window(conn, width, height, "Vitra Showcase (M:MSAA S:Stencil B:Blend)");
    vitra_device *dev = NULL;
    if (!win || vitra_device_create(NULL, &dev) != VITRA_OK) { fprintf(stderr, "vitra_showcase: cannot start\n"); return 1; }

    enum { SEGS = 32, RINGS = 20 };
    svtx sverts[(RINGS + 1) * (SEGS + 1)];
    uint16_t sidx[RINGS * SEGS * 6];
    uint32_t snv = 0, sni = 0;
    build_sphere(sverts, sidx, SEGS, RINGS, &snv, &sni);

    static const gvtx panel[4] = {
        {{-0.75f,  0.55f, 0.0f}},
        {{-0.75f, -0.55f, 0.0f}},
        {{ 0.75f,  0.55f, 0.0f}},
        {{ 0.75f, -0.55f, 0.0f}},
    };

    vitra_buffer *vb_s = NULL, *ib_s = NULL, *vb_p = NULL;
    vitra_buffer_desc bds = {sizeof(bds), snv * sizeof(svtx), VITRA_BUFFER_VERTEX};
    vitra_buffer_desc bdi = {sizeof(bdi), sni * sizeof(uint16_t), VITRA_BUFFER_INDEX};
    vitra_buffer_desc bdp = {sizeof(bdp), sizeof(panel), VITRA_BUFFER_VERTEX};
    vitra_buffer_create(dev, &bds, sverts, &vb_s);
    vitra_buffer_create(dev, &bdi, sidx, &ib_s);
    vitra_buffer_create(dev, &bdp, panel, &vb_p);

    vitra_texture *tex = make_sphere_texture(dev);
    vitra_sampler *smp = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0, 0, 0};
    vitra_sampler_create(dev, &sd, &smp);

    vitra_pipeline *sp1 = NULL, *op1 = NULL, *gp1 = NULL;
    vitra_pipeline *sp4 = NULL, *op4 = NULL, *gp4 = NULL;
    if (!make_pipelines(dev, 1, &sp1, &op1, &gp1) || !make_pipelines(dev, 4, &sp4, &op4, &gp4)) {
        fprintf(stderr, "vitra_showcase: pipeline create failed\n");
        return 1;
    }

    vitra_swapchain *sc = NULL;
    vitra_swapchain_desc scd = {sizeof(scd), VITRA_SURFACE_WINDOW, win, 0, 0, 0};
    vitra_swapchain_create(dev, &scd, &sc);
    vitra_cmdlist *list = NULL;
    vitra_cmdlist_create(dev, &list);

    vitra_texture *ds1 = NULL, *ds4 = NULL, *ms_color = NULL;
    int dw = 0, dh = 0;
    float yaw = 0.4f, pitch = 0.25f, dist = 4.2f;
    bool dragging = false, running = true;
    int lastx = 0, lasty = 0;
    double start = now_sec(), last = start;
    int frames = 0;
    vd_event ev;

    printf("vitra_showcase: ready\n");
    fflush(stdout);

    while (running && (seconds < 0 || now_sec() - start < (double)seconds)) {
        double t0 = now_sec();
        float t = (float)(t0 - start);
        vitra_texture *target = NULL;
        vitra_swapchain_acquire(sc, &target);
        int w = 0, h = 0;
        vitra_texture_size(target, &w, &h);
        if (w != dw || h != dh) {
            vitra_texture_destroy(ds1);
            vitra_texture_destroy(ds4);
            vitra_texture_destroy(ms_color);
            vitra_texture_desc dtd = {sizeof(dtd), VITRA_FORMAT_D24S8, w, h, 1, 1, VITRA_TEXTURE_DEPTH};
            vitra_texture_create(dev, &dtd, &ds1);
            dtd.samples = 4;
            vitra_texture_create(dev, &dtd, &ds4);
            vitra_texture_desc md = {sizeof(md), VITRA_FORMAT_BGRA8, w, h, 1, 4, VITRA_TEXTURE_TARGET};
            vitra_texture_create(dev, &md, &ms_color);
            dw = w; dh = h;
        }

        vitra_vec3 eye = vitra_v3(dist * cosf(pitch) * sinf(yaw), dist * sinf(pitch), dist * cosf(pitch) * cosf(yaw));
        vitra_mat4 view = vitra_look_at(eye, vitra_v3(0, 0, 0), vitra_v3(0, 1, 0));
        vitra_mat4 vp = vitra_mat4_mul(vitra_perspective(0.8f, (float)w / (float)h, 0.2f, 40.0f), view);
        vitra_mat4 model = vitra_rotate(t * 0.55f, 0, 1, 0);

        phong_vsl_u_Scene scene;
        memcpy(scene.view_proj.m, vp.m, sizeof(scene.view_proj.m));
        memcpy(scene.model.m, model.m, sizeof(scene.model.m));
        scene.light_dir = (vsl_v3){0.55f, 0.72f, 0.65f};
        scene.ambient = 0.22f;
        scene.eye_pos = (vsl_v3){eye.x, eye.y, eye.z};
        scene.shininess = 48.0f;

        vitra_cmd_reset(list);
        vitra_pass_desc pass = {
            .struct_size = sizeof(pass),
            .color = msaa ? ms_color : target,
            .color_load = VITRA_LOAD_CLEAR,
            .color_store = msaa ? VITRA_STORE_DONT_CARE : VITRA_STORE_KEEP,
            .clear_color = {0.06f, 0.08f, 0.12f, 1.0f},
            .resolve = msaa ? target : NULL,
            .depth = msaa ? ds4 : ds1,
            .depth_load = VITRA_LOAD_CLEAR,
            .depth_store = VITRA_STORE_DONT_CARE,
            .clear_depth = 1.0f,
            .clear_stencil = 0,
        };
        vitra_cmd_begin_pass(list, &pass);

        // 1. Textured .vsl Phong sphere (marks stencil = 1)
        vitra_cmd_set_stencil_ref(list, 1);
        vitra_cmd_set_pipeline(list, msaa ? sp4 : sp1);
        vitra_cmd_set_uniforms(list, 0, &scene, sizeof(scene));
        vitra_cmd_set_texture(list, 0, tex, smp);
        vitra_cmd_set_vertex_buffer(list, 0, vb_s, 0);
        vitra_cmd_set_index_buffer(list, ib_s, 0, VITRA_INDEX_U16);
        vitra_cmd_draw_indexed(list, sni, 1, 0, 0, 0);

        // 2. Stencil outline (only draws where stencil != 1)
        if (show_outline) {
            flat_uniform fu;
            fu.mvp = vitra_mat4_mul(vp, vitra_mat4_mul(model, mat4_scale(1.06f)));
            fu.color[0] = 0.35f; fu.color[1] = 0.82f; fu.color[2] = 1.0f; fu.color[3] = 1.0f;
            vitra_cmd_set_pipeline(list, msaa ? op4 : op1);
            vitra_cmd_set_uniforms(list, 0, &fu, sizeof(fu));
            vitra_cmd_draw_indexed(list, sni, 1, 0, 0, 0);
        }

        // 3. Orbiting translucent alpha-blended panels
        if (show_glass) {
            static const float pcols[3][4] = {
                {0.98f, 0.36f, 0.42f, 0.38f},
                {0.28f, 0.90f, 0.62f, 0.38f},
                {0.98f, 0.78f, 0.25f, 0.38f},
            };
            vitra_cmd_set_pipeline(list, msaa ? gp4 : gp1);
            vitra_cmd_set_vertex_buffer(list, 0, vb_p, 0);
            for (int k = 0; k < 3; k++) {
                float ang = t * 0.7f + (float)k * (2.0f * 3.14159265f / 3.0f);
                vitra_mat4 tr = vitra_mat4_identity();
                tr.m[12] = cosf(ang) * 1.95f;
                tr.m[13] = sinf(ang * 1.5f) * 0.35f;
                tr.m[14] = sinf(ang) * 1.95f;
                vitra_mat4 pm = vitra_mat4_mul(tr, vitra_rotate(-ang, 0, 1, 0));
                flat_uniform fu;
                fu.mvp = vitra_mat4_mul(vp, pm);
                memcpy(fu.color, pcols[k], sizeof(fu.color));
                vitra_cmd_set_uniforms(list, 0, &fu, sizeof(fu));
                vitra_cmd_draw(list, 4, 1, 0, 0);
            }
        }

        vitra_cmd_end_pass(list);
        if (vitra_submit(dev, &list, 1, NULL) != VITRA_OK) break;
        vitra_swapchain_present(sc);
        frames++;

        for (bool shown = false; !shown && running;) {
            if (vd_next_event(conn, &ev, 1000) <= 0) break;
            switch (ev.type) {
            case VD_FRAME: shown = true; break;
            case VD_CLOSE: running = false; break;
            case VD_CONFIGURE: vd_resize(win, ev.width, ev.height); break;
            case VD_POINTER_BUTTON:
                if (ev.button == VD_BTN_LEFT) { dragging = ev.pressed; lastx = ev.x; lasty = ev.y; }
                break;
            case VD_POINTER_MOTION:
                if (dragging) {
                    yaw -= (ev.x - lastx) * 0.01f;
                    pitch += (ev.y - lasty) * 0.01f;
                    if (pitch > 1.3f) pitch = 1.3f;
                    if (pitch < -1.3f) pitch = -1.3f;
                    lastx = ev.x; lasty = ev.y;
                }
                break;
            case VD_SCROLL:
                dist *= ev.dy > 0 ? 1.1f : 1.0f / 1.1f;
                if (dist < 2.2f) dist = 2.2f;
                if (dist > 14.0f) dist = 14.0f;
                break;
            case VD_KEY:
                if (ev.pressed == 1) {
                    if (ev.code == 50 || ev.ch == 'm' || ev.ch == 'M') {
                        msaa = !msaa;
                        printf("vitra_showcase: %s\n", msaa ? "4x MSAA on" : "4x MSAA off");
                    } else if (ev.code == 31 || ev.ch == 's' || ev.ch == 'S') {
                        show_outline = !show_outline;
                        printf("vitra_showcase: stencil outline %s\n", show_outline ? "on" : "off");
                    } else if (ev.code == 48 || ev.ch == 'b' || ev.ch == 'B') {
                        show_glass = !show_glass;
                        printf("vitra_showcase: translucent panels %s\n", show_glass ? "on" : "off");
                    }
                    fflush(stdout);
                }
                break;
            default: break;
            }
        }
        double tn = now_sec();
        if (tn - last >= 1.0) {
            printf("vitra_showcase: %.1f fps (%s, outline=%d, blend=%d)\n",
                   frames / (tn - last), msaa ? "4x MSAA" : "1x", show_outline, show_glass);
            fflush(stdout);
            frames = 0;
            last = tn;
        }
    }

    vitra_texture_destroy(ds1);
    vitra_texture_destroy(ds4);
    vitra_texture_destroy(ms_color);
    vitra_cmdlist_destroy(list);
    vitra_swapchain_destroy(sc);
    vitra_pipeline_destroy(sp1); vitra_pipeline_destroy(op1); vitra_pipeline_destroy(gp1);
    vitra_pipeline_destroy(sp4); vitra_pipeline_destroy(op4); vitra_pipeline_destroy(gp4);
    vitra_sampler_destroy(smp);
    vitra_texture_destroy(tex);
    vitra_buffer_destroy(vb_s);
    vitra_buffer_destroy(ib_s);
    vitra_buffer_destroy(vb_p);
    vitra_device_destroy(dev);
    vd_destroy_window(win);
    vd_disconnect(conn);
    return 0;
}
