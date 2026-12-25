// vitra_cube - a field of spinning, lit cubes drawn with Vitra in a window. Also Vitra's
// benchmark: it prints frames per second and the time Vitra takes per frame.
//   vitra_cube [--cubes N] [--frames N] [--size WxH] [--msaa]   (press M to toggle 4x MSAA)
//   N cubes per side (default 4, so 64 cubes, 768 triangles); --frames stops after N frames
#include "vitra.h"
#include "vitra_math.h"
#include "vos_display.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { float pos[3], normal[3], color[3]; } vertex;

typedef struct {
    vitra_mat4 view_proj;
    vitra_mat4 model;           // rotation, shared by all cubes
    float spacing;
    int side;
} scene;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static void cube_vs(void *user, const vitra_bindings *b, const float *const *attrs, uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)user; (void)vi;
    const scene *s = b->uniforms[0];
    int side = s->side;
    float ox = ((float)(ii % side) - (side - 1) * 0.5f) * s->spacing;
    float oy = ((float)(ii / side % side) - (side - 1) * 0.5f) * s->spacing;
    float oz = ((float)(ii / (side * side)) - (side - 1) * 0.5f) * s->spacing;
    vitra_vec4 p = vitra_mat4_apply(s->model, (vitra_vec4){attrs[0][0], attrs[0][1], attrs[0][2], 1.0f});
    p.x += ox; p.y += oy; p.z += oz;
    vitra_vec4 c = vitra_mat4_apply(s->view_proj, p);
    pos[0] = c.x; pos[1] = c.y; pos[2] = c.z; pos[3] = c.w;
    vitra_vec4 n = vitra_mat4_apply(s->model, (vitra_vec4){attrs[1][0], attrs[1][1], attrs[1][2], 0.0f});
    float light = 0.25f + 0.75f * fmaxf(0.0f, n.x * 0.39f + n.y * 0.78f + n.z * 0.49f);
    // A tint that changes across the field
    float t = (float)ii / (float)(side * side * side);
    var[0] = attrs[2][0] * light * (0.7f + 0.3f * t);
    var[1] = attrs[2][1] * light;
    var[2] = attrs[2][2] * light * (1.0f - 0.3f * t);
}

static void cube_fs(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    (void)user; (void)b;
    for (int lane = 0; lane < 4; lane++) {
        out->color[0][lane] = q->var[0][lane];
        out->color[1][lane] = q->var[1][lane];
        out->color[2][lane] = q->var[2][lane];
        out->color[3][lane] = 1.0f;
    }
}

static int make_cube(vertex *v, uint16_t *idx)
{
    static const float face[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    static const float color[6][3] = {{0.95f, 0.35f, 0.3f}, {0.3f, 0.75f, 0.95f}, {0.98f, 0.82f, 0.3f},
                                      {0.4f, 0.85f, 0.45f}, {0.75f, 0.45f, 0.95f}, {0.95f, 0.6f, 0.25f}};
    int nv = 0, ni = 0;
    for (int f = 0; f < 6; f++) {
        const float *n = face[f];
        // Two axes in the face's plane with u x w = n, so the corners below run CCW seen from outside
        int a = f / 2;
        float u[3] = {0, 0, 0}, w[3] = {0, 0, 0};
        u[(a + 1) % 3] = 1.0f;
        w[(a + 2) % 3] = 1.0f;
        if (n[a] < 0) { float t[3]; memcpy(t, u, sizeof(t)); memcpy(u, w, sizeof(u)); memcpy(w, t, sizeof(w)); }
        static const float corner[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (int k = 0; k < 4; k++) {
            vertex *x = &v[nv + k];
            for (int i = 0; i < 3; i++) {
                x->pos[i] = 0.5f * (n[i] + corner[k][0] * u[i] + corner[k][1] * w[i]);
                x->normal[i] = n[i];
                x->color[i] = color[f][i];
            }
        }
        uint16_t q[6] = {0, 1, 2, 0, 2, 3};
        for (int i = 0; i < 6; i++) idx[ni + i] = (uint16_t)(nv + q[i]);
        nv += 4;
        ni += 6;
    }
    return ni;
}

int main(int argc, char **argv)
{
    int side = 4, frames = 0, width = 640, height = 480;
    bool msaa = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--cubes") && i + 1 < argc) side = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &width, &height);
        else if (!strcmp(argv[i], "--msaa")) msaa = true;
        else { fprintf(stderr, "usage: vitra_cube [--cubes N] [--frames N] [--size WxH] [--msaa]\n"); return 2; }
    }
    if (side < 1) side = 1;
    if (side > 16) side = 16;
    vd_connection *conn = vd_connect();
    if (!conn) { fprintf(stderr, "vitra_cube: no window server\n"); return 1; }
    vd_window *win = vd_create_window(conn, width, height, "Vitra Cubes");
    vitra_device *dev;
    if (!win || vitra_device_create(NULL, &dev) != VITRA_OK) { fprintf(stderr, "vitra_cube: cannot start\n"); return 1; }
    vitra_info_out info;
    vitra_info(dev, &info);
    printf("vitra_cube: %s, %u workers, %d cubes\n", info.renderer, info.workers, side * side * side);

    vertex verts[24];
    uint16_t idx[36];
    int nidx = make_cube(verts, idx);
    vitra_buffer *vb, *ib;
    vitra_buffer_desc vd = {sizeof(vd), sizeof(verts), VITRA_BUFFER_VERTEX};
    vitra_buffer_desc id = {sizeof(id), sizeof(idx), VITRA_BUFFER_INDEX};
    vitra_buffer_create(dev, &vd, verts, &vb);
    vitra_buffer_create(dev, &id, idx, &ib);

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = cube_vs;
    pd.fragment_fn = cube_fs;
    pd.nvaryings = 3;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.attributes[2] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 24};
    pd.buffers[0].stride = sizeof(vertex);
    pd.cull = VITRA_CULL_BACK;
    pd.depth_test = pd.depth_write = 1;
    pd.depth_compare = VITRA_COMPARE_LESS;
    pd.samples = 1;
    vitra_pipeline *pipe1, *pipe4;
    if (vitra_pipeline_create(dev, &pd, &pipe1) != VITRA_OK) return 1;
    pd.samples = 4;
    if (vitra_pipeline_create(dev, &pd, &pipe4) != VITRA_OK) return 1;

    vitra_swapchain_desc sd = {sizeof(sd), VITRA_SURFACE_WINDOW, win, 0, 0, 0};
    vitra_swapchain *sc;
    if (vitra_swapchain_create(dev, &sd, &sc) != VITRA_OK) return 1;
    vitra_texture *depth1 = NULL, *depth4 = NULL, *ms_color = NULL;
    int dw = 0, dh = 0;
    vitra_cmdlist *list;
    vitra_cmdlist_create(dev, &list);

    double start = now(), last = start, busy = 0;
    int count = 0, second = 0;
    bool running = true;
    vd_event ev;
    while (running && (frames == 0 || count < frames)) {
        vitra_texture *target;
        vitra_swapchain_acquire(sc, &target);
        int w, h;
        vitra_texture_size(target, &w, &h);
        if (w != dw || h != dh) {
            vitra_texture_destroy(depth1);
            vitra_texture_destroy(depth4);
            vitra_texture_destroy(ms_color);
            vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_D32F, w, h, 1, 1, VITRA_TEXTURE_DEPTH};
            vitra_texture_create(dev, &td, &depth1);
            td.samples = 4;
            vitra_texture_create(dev, &td, &depth4);
            vitra_texture_desc md = {sizeof(md), VITRA_FORMAT_BGRA8, w, h, 1, 4, VITRA_TEXTURE_TARGET};
            vitra_texture_create(dev, &md, &ms_color);
            dw = w;
            dh = h;
        }
        double t0 = now();
        float t = (float)(t0 - start);
        scene s;
        s.side = side;
        s.spacing = 1.9f;
        float dist = 3.2f * side + 2.0f;
        vitra_mat4 view = vitra_look_at(vitra_v3(dist * 0.55f, dist * 0.4f, dist * 0.75f), vitra_v3(0, 0, 0), vitra_v3(0, 1, 0));
        s.view_proj = vitra_mat4_mul(vitra_perspective(0.9f, (float)w / (float)h, 0.5f, dist * 3.0f), view);
        s.model = vitra_mat4_mul(vitra_rotate(t * 0.9f, 0, 1, 0), vitra_rotate(t * 0.6f, 1, 0, 0));
        vitra_cmd_reset(list);
        vitra_pass_desc p;
        memset(&p, 0, sizeof(p));
        p.struct_size = sizeof(p);
        p.color = msaa ? ms_color : target;
        p.color_load = VITRA_LOAD_CLEAR;
        p.color_store = msaa ? VITRA_STORE_DONT_CARE : VITRA_STORE_KEEP;
        p.resolve = msaa ? target : NULL;
        p.clear_color[0] = 0.07f; p.clear_color[1] = 0.08f; p.clear_color[2] = 0.11f; p.clear_color[3] = 1.0f;
        p.depth = msaa ? depth4 : depth1;
        p.depth_load = VITRA_LOAD_CLEAR;
        p.depth_store = VITRA_STORE_DONT_CARE;
        p.clear_depth = 1.0f;
        vitra_cmd_begin_pass(list, &p);
        vitra_cmd_set_pipeline(list, msaa ? pipe4 : pipe1);
        vitra_cmd_set_uniforms(list, 0, &s, sizeof(s));
        vitra_cmd_set_vertex_buffer(list, 0, vb, 0);
        vitra_cmd_set_index_buffer(list, ib, 0, VITRA_INDEX_U16);
        vitra_cmd_draw_indexed(list, (uint32_t)nidx, (uint32_t)(side * side * side), 0, 0, 0);
        vitra_cmd_end_pass(list);
        vitra_result r = vitra_submit(dev, &list, 1, NULL);
        busy += now() - t0;
        if (r != VITRA_OK) { fprintf(stderr, "vitra_cube: %s\n", vitra_result_name(r)); break; }
        vitra_swapchain_present(sc);
        count++;
        second++;
        // Wait for the frame to reach the screen; handle input and resizes meanwhile
        for (bool shown = false; !shown && running;) {
            if (vd_next_event(conn, &ev, 1000) <= 0) break;
            if (ev.type == VD_FRAME) shown = true;
            else if (ev.type == VD_CLOSE) running = false;
            else if (ev.type == VD_CONFIGURE) vd_resize(win, ev.width, ev.height);
            else if (ev.type == VD_KEY && ev.pressed == 1 && (ev.code == 50 || ev.ch == 'm' || ev.ch == 'M')) {
                msaa = !msaa;
                printf("vitra_cube: %s\n", msaa ? "4x MSAA on" : "4x MSAA off");
                fflush(stdout);
            }
        }
        double tn = now();
        if (tn - last >= 1.0) {
            printf("vitra_cube: %.1f fps, %.2f ms per frame in Vitra (%s)\n", second / (tn - last), busy * 1000.0 / second, msaa ? "4x MSAA" : "1x");
            fflush(stdout);
            last = tn;
            second = 0;
            busy = 0;
        }
    }
    double total = now() - start;
    printf("vitra_cube: done %d frames in %.2f s\n", count, total);
    vitra_cmdlist_destroy(list);
    vitra_texture_destroy(depth1);
    vitra_texture_destroy(depth4);
    vitra_texture_destroy(ms_color);
    vitra_swapchain_destroy(sc);
    vitra_pipeline_destroy(pipe1);
    vitra_pipeline_destroy(pipe4);
    vitra_buffer_destroy(vb);
    vitra_buffer_destroy(ib);
    vitra_device_destroy(dev);
    vd_destroy_window(win);
    vd_disconnect(conn);
    return 0;
}
