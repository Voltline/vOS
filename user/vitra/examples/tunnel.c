// vitra_tunnel - animated 3D perspective tunnel driven by tunnel.vsl (AOT-compiled via vslc),
// showcasing trilinear mipmapping, scrolling UVs, distance fog, and 4x MSAA.
// Controls: M toggles 4x MSAA, Space pauses/resumes motion.
// Usage: vitra_tunnel [--seconds N] [--size WxH] [--no-msaa]
#include "vitra.h"
#include "vitra_math.h"
#include "vos_display.h"
#include "tunnel_vsl.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { float pos[3], uv[2]; } tvtx;

static double now_sec(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static void build_tunnel(tvtx *verts, uint16_t *idx, int sides, int rings, uint32_t *out_nv, uint32_t *out_ni)
{
    uint32_t nv = 0, ni = 0;
    const float radius = 2.0f;
    const float length = 36.0f;
    for (int r = 0; r <= rings; r++) {
        float t = (float)r / (float)rings;
        float z = -t * length;
        for (int s = 0; s <= sides; s++) {
            float u = (float)s / (float)sides;
            float ang = 2.0f * 3.14159265f * u + 3.14159265f / (float)sides;
            verts[nv++] = (tvtx){{cosf(ang) * radius, sinf(ang) * radius, z}, {u * 4.0f, t * 14.0f}};
        }
    }
    for (int r = 0; r < rings; r++) {
        for (int s = 0; s < sides; s++) {
            uint16_t a = (uint16_t)(r * (sides + 1) + s);
            uint16_t b = (uint16_t)(a + sides + 1);
            idx[ni++] = a; idx[ni++] = b; idx[ni++] = (uint16_t)(a + 1);
            idx[ni++] = (uint16_t)(a + 1); idx[ni++] = b; idx[ni++] = (uint16_t)(b + 1);
        }
    }
    *out_nv = nv;
    *out_ni = ni;
}

static vitra_texture *make_wall_texture(vitra_device *dev)
{
    enum { S = 64 };
    uint8_t px[S * S * 4];
    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            int gx = (x % 16 == 0) || (x % 16 == 1);
            int gy = (y % 16 == 0) || (y % 16 == 1);
            int cell = ((x / 16) ^ (y / 16)) & 1;
            int idx = (y * S + x) * 4;
            if (gx || gy) {
                px[idx] = 80; px[idx + 1] = 225; px[idx + 2] = 255; px[idx + 3] = 255;
            } else if (cell) {
                px[idx] = 36; px[idx + 1] = 52; px[idx + 2] = 110; px[idx + 3] = 255;
            } else {
                px[idx] = 135; px[idx + 1] = 48; px[idx + 2] = 148; px[idx + 3] = 255;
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

int main(int argc, char **argv)
{
    int seconds = -1, width = 720, height = 540;
    bool msaa = true, paused = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &width, &height);
        else if (!strcmp(argv[i], "--no-msaa")) msaa = false;
        else { fprintf(stderr, "usage: vitra_tunnel [--seconds N] [--size WxH] [--no-msaa]\n"); return 2; }
    }

    vd_connection *conn = vd_connect();
    if (!conn) { fprintf(stderr, "vitra_tunnel: no window server\n"); return 1; }
    vd_window *win = vd_create_window(conn, width, height, "Vitra Tunnel (M:MSAA Space:Pause)");
    vitra_device *dev = NULL;
    if (!win || vitra_device_create(NULL, &dev) != VITRA_OK) { fprintf(stderr, "vitra_tunnel: cannot start\n"); return 1; }

    enum { SIDES = 12, RINGS = 24 };
    tvtx verts[(RINGS + 1) * (SIDES + 1)];
    uint16_t idx[RINGS * SIDES * 6];
    uint32_t nv = 0, ni = 0;
    build_tunnel(verts, idx, SIDES, RINGS, &nv, &ni);

    vitra_buffer *vb = NULL, *ib = NULL;
    vitra_buffer_desc bdv = {sizeof(bdv), nv * sizeof(tvtx), VITRA_BUFFER_VERTEX};
    vitra_buffer_desc bdi = {sizeof(bdi), ni * sizeof(uint16_t), VITRA_BUFFER_INDEX};
    vitra_buffer_create(dev, &bdv, verts, &vb);
    vitra_buffer_create(dev, &bdi, idx, &ib);

    vitra_texture *tex = make_wall_texture(dev);
    vitra_sampler *smp = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR,
                             VITRA_ADDRESS_REPEAT, VITRA_ADDRESS_REPEAT, 0, 0, 0};
    vitra_sampler_create(dev, &sd, &smp);

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = tunnel_vsl_vs;
    pd.fragment_fn = tunnel_vsl_fs;
    pd.nvaryings = tunnel_vsl_nvaryings;
    pd.flags = tunnel_vsl_flags;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 12};
    pd.buffers[0].stride = sizeof(tvtx);
    pd.cull = VITRA_CULL_NONE;
    pd.depth_test = pd.depth_write = 1;
    pd.depth_compare = VITRA_COMPARE_LESS;
    pd.samples = 1;
    vitra_pipeline *pipe1 = NULL, *pipe4 = NULL;
    if (vitra_pipeline_create(dev, &pd, &pipe1) != VITRA_OK) return 1;
    pd.samples = 4;
    if (vitra_pipeline_create(dev, &pd, &pipe4) != VITRA_OK) return 1;

    vitra_swapchain *sc = NULL;
    vitra_swapchain_desc scd = {sizeof(scd), VITRA_SURFACE_WINDOW, win, 0, 0, 0};
    vitra_swapchain_create(dev, &scd, &sc);
    vitra_cmdlist *list = NULL;
    vitra_cmdlist_create(dev, &list);

    vitra_texture *d1 = NULL, *d4 = NULL, *ms_color = NULL;
    int dw = 0, dh = 0;
    double start = now_sec(), last = start, anim_t = 0.0, prev = start;
    int frames = 0;
    bool running = true;
    vd_event ev;

    printf("vitra_tunnel: ready\n");
    fflush(stdout);

    while (running && (seconds < 0 || now_sec() - start < (double)seconds)) {
        double t0 = now_sec();
        if (!paused) anim_t += (t0 - prev);
        prev = t0;

        vitra_texture *target = NULL;
        vitra_swapchain_acquire(sc, &target);
        int w = 0, h = 0;
        vitra_texture_size(target, &w, &h);
        if (w != dw || h != dh) {
            vitra_texture_destroy(d1);
            vitra_texture_destroy(d4);
            vitra_texture_destroy(ms_color);
            vitra_texture_desc dtd = {sizeof(dtd), VITRA_FORMAT_D32F, w, h, 1, 1, VITRA_TEXTURE_DEPTH};
            vitra_texture_create(dev, &dtd, &d1);
            dtd.samples = 4;
            vitra_texture_create(dev, &dtd, &d4);
            vitra_texture_desc md = {sizeof(md), VITRA_FORMAT_BGRA8, w, h, 1, 4, VITRA_TEXTURE_TARGET};
            vitra_texture_create(dev, &md, &ms_color);
            dw = w; dh = h;
        }

        vitra_mat4 roll = vitra_rotate((float)anim_t * 0.35f, 0, 0, 1);
        vitra_mat4 vp = vitra_mat4_mul(vitra_perspective(1.05f, (float)w / (float)h, 0.2f, 45.0f), roll);

        tunnel_vsl_u_Tunnel u;
        memcpy(u.view_proj.m, vp.m, sizeof(u.view_proj.m));
        u.time = (float)anim_t;
        u.fog_dist = 32.0f;
        u.pad0 = 0.0f;
        u.pad1 = 0.0f;

        vitra_cmd_reset(list);
        vitra_pass_desc pass = {
            .struct_size = sizeof(pass),
            .color = msaa ? ms_color : target,
            .color_load = VITRA_LOAD_CLEAR,
            .color_store = msaa ? VITRA_STORE_DONT_CARE : VITRA_STORE_KEEP,
            .clear_color = {0.05f, 0.06f, 0.14f, 1.0f},
            .resolve = msaa ? target : NULL,
            .depth = msaa ? d4 : d1,
            .depth_load = VITRA_LOAD_CLEAR,
            .depth_store = VITRA_STORE_DONT_CARE,
            .clear_depth = 1.0f,
        };
        vitra_cmd_begin_pass(list, &pass);
        vitra_cmd_set_pipeline(list, msaa ? pipe4 : pipe1);
        vitra_cmd_set_uniforms(list, 0, &u, sizeof(u));
        vitra_cmd_set_texture(list, 0, tex, smp);
        vitra_cmd_set_vertex_buffer(list, 0, vb, 0);
        vitra_cmd_set_index_buffer(list, ib, 0, VITRA_INDEX_U16);
        vitra_cmd_draw_indexed(list, ni, 1, 0, 0, 0);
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
            case VD_KEY:
                if (ev.pressed == 1) {
                    if (ev.code == 50 || ev.ch == 'm' || ev.ch == 'M') {
                        msaa = !msaa;
                        printf("vitra_tunnel: %s\n", msaa ? "4x MSAA on" : "4x MSAA off");
                    } else if (ev.code == 57 || ev.ch == ' ') {
                        paused = !paused;
                    }
                    fflush(stdout);
                }
                break;
            default: break;
            }
        }
        double tn = now_sec();
        if (tn - last >= 1.0) {
            printf("vitra_tunnel: %.1f fps (%s)\n", frames / (tn - last), msaa ? "4x MSAA" : "1x");
            fflush(stdout);
            frames = 0;
            last = tn;
        }
    }

    vitra_texture_destroy(d1);
    vitra_texture_destroy(d4);
    vitra_texture_destroy(ms_color);
    vitra_cmdlist_destroy(list);
    vitra_swapchain_destroy(sc);
    vitra_pipeline_destroy(pipe1);
    vitra_pipeline_destroy(pipe4);
    vitra_sampler_destroy(smp);
    vitra_texture_destroy(tex);
    vitra_buffer_destroy(vb);
    vitra_buffer_destroy(ib);
    vitra_device_destroy(dev);
    vd_destroy_window(win);
    vd_disconnect(conn);
    return 0;
}
