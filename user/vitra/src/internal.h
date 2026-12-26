// internal.h - what Vitra's stages share: the objects behind the handles, the command stream,
// and the types and entry points of each stage (docs/vitra-plan.md section 5). Changing a type
// or a stage's entry point needs a line in work-split Messages first.
#ifndef VITRA_INTERNAL_H
#define VITRA_INTERNAL_H

#include "vitra.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VT_MAX_VARYINGS VITRA_MAX_VARYINGS
#define VT_TILE 64              // pixels per tile side
#define VT_MAX_SAMPLES 4

// ---- objects ----

typedef struct vt_pool vt_pool;
typedef struct vt_worker vt_worker;

struct vitra_device {
    uint32_t workers;           // including the submitting thread
    bool validate;
    bool stats;                 // $VITRA_STATS=1: print each pass's timings on stderr
    vt_pool *pool;
    vt_worker *worker;          // [workers]: per-thread tile buffers and scratch
    char renderer[96];
    // Memory kept from pass to pass, so that a frame does not map and fault in fresh pages:
    // the vertex shader's output and triangle list, and free triangle blocks of VT_BLOCK
    void *vcache, *lcache;
    size_t vcache_size, lcache_size;
    struct vt_tri **free_blocks;
    uint32_t nfree_blocks, cap_free_blocks;
    // Submission: `run` is held while a pass runs, so one runs at a time. A submit with a fence
    // goes to the queue, which the submission thread (started with the first one) runs.
    pthread_mutex_t run;
    pthread_t submitter;
    bool has_submitter, stop, qbusy;
    pthread_mutex_t qlock;
    pthread_cond_t qcond, qidle;
    struct vt_submission *queue, *queue_tail;
    void *gpu;                  // optional Virgl GPU backend (virgl.c)
};

struct vt_submission {
    struct vt_submission *next;
    vitra_cmdlist **lists;
    int n;
    vitra_fence *fence;
};

#define VT_BLOCK 320            // triangles per cached block (an assembly chunk is 256)

struct vitra_buffer {
    vitra_device *dev;
    uint8_t *data;
    size_t size;
    uint32_t usage;
    void *gpu;
};

struct vitra_texture {
    vitra_device *dev;
    vitra_format format;
    int width, height;          // of level 0
    int levels, samples;
    uint32_t usage;
    uint32_t bpp;               // bytes per texel (per sample)
    uint8_t *data;              // level 0 first; samples of one pixel are next to each other
    size_t offset[16];          // byte offset of each level
    int lw[16], lh[16];         // size of each level
    bool external;              // data belongs to someone else (a window or the framebuffer)
    void *gpu;
};

struct vitra_sampler {
    vitra_sampler_desc d;
    void *gpu;
};

struct vitra_pipeline {
    vitra_device *dev;
    vitra_pipeline_desc d;      // with defaults filled in
    uint32_t nattributes;
    void *gpu;
};

struct vitra_fence {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool signalled;
    vitra_result result;        // of the submission that signalled it
};

// ---- the command stream ----
// Commands are records in one growing byte array: a vt_cmd header, then the op's payload.

enum {
    VT_CMD_BEGIN_PASS = 1, VT_CMD_END_PASS, VT_CMD_PIPELINE, VT_CMD_VERTEX_BUFFER, VT_CMD_INDEX_BUFFER,
    VT_CMD_UNIFORMS, VT_CMD_TEXTURE, VT_CMD_VIEWPORT, VT_CMD_SCISSOR, VT_CMD_STENCIL_REF,
    VT_CMD_DRAW, VT_CMD_DRAW_INDEXED, VT_CMD_COPY_TEXTURE,
};

typedef struct {
    uint32_t op;
    uint32_t size;              // bytes of the whole record, header included, a multiple of 8
} vt_cmd;

struct vitra_cmdlist {
    vitra_device *dev;
    uint8_t *data;
    size_t used, cap;
    vitra_result error;         // the first recording error
    bool in_pass;
};

typedef struct { vitra_pass_desc pass; } vt_cmd_begin_pass;
typedef struct { vitra_pipeline *p; } vt_cmd_pipeline;
typedef struct { int slot; vitra_buffer *b; size_t offset; } vt_cmd_vertex_buffer;
typedef struct { vitra_buffer *b; size_t offset; vitra_index_type type; } vt_cmd_index_buffer;
typedef struct { int slot; uint32_t size; /* then the bytes */ } vt_cmd_uniforms;
typedef struct { int slot; vitra_texture *t; vitra_sampler *s; } vt_cmd_texture;
typedef struct { float x, y, w, h, zmin, zmax; } vt_cmd_viewport;
typedef struct { int x, y, w, h; } vt_cmd_scissor;
typedef struct { uint32_t ref; } vt_cmd_stencil_ref;
typedef struct { uint32_t count, instances, first, first_instance; int32_t base_vertex; bool indexed; } vt_cmd_draw;
typedef struct { vitra_texture *src, *dst; } vt_cmd_copy_texture;

// ---- a pass, as the queue runs it ----

typedef struct {                // the state one draw call sees, snapshot at the draw
    const vitra_pipeline *pipeline;
    vitra_bindings bindings;    // uniforms point into the command list
    uint32_t uniform_size[VITRA_MAX_UNIFORM_SLOTS];
    const vitra_buffer *vb[VITRA_MAX_VERTEX_BUFFERS];
    size_t vb_offset[VITRA_MAX_VERTEX_BUFFERS];
    const vitra_buffer *ib;
    size_t ib_offset;
    vitra_index_type index_type;
    float viewport[6];          // x, y, w, h, zmin, zmax
    int scissor[4];             // x0, y0, x1, y1 (exclusive), inside the target
    uint32_t stencil_ref;
    vt_cmd_draw call;
} vt_draw;

typedef struct {                // a vertex after the vertex shader
    float pos[4];               // clip space
    float var[VT_MAX_VARYINGS];
} vt_vertex;

typedef struct {                // a vertex after clipping and the viewport transform, for setup
    float x, y;                 // window pixels (pixel centres at +0.5)
    float z;                    // depth, after the viewport's depth range
    float inv_w;                // 1 / clip w
    float var[VT_MAX_VARYINGS]; // as the vertex shader wrote them (setup divides by w)
} vt_wvertex;

typedef struct vt_tri {         // a triangle after setup, as the tile rasterizer reads it
    int32_t x[3], y[3];         // 28.4 window coordinates
    int32_t minx, miny, maxx, maxy; // bounding box in pixels, inclusive, clipped to the scissor
    int64_t a[3], b[3], c[3];   // edge functions e(x,y) = a*x + b*y + c in 28.4, top-left bias in c
    float zplane[3];            // z = zplane[0] + zplane[1]*x + zplane[2]*y (x, y in pixels)
    float wplane[3];            // 1/w, the same way
    float vplane[VT_MAX_VARYINGS][3]; // each varying/w, the same way
    uint32_t nvar;
    uint32_t draw;              // index into vt_pass.draws
    uint8_t front;
} vt_tri;

typedef struct {                // one tile's triangles, in submission order
    uint32_t *tri;              // indices into vt_pass.tri
    uint32_t count, cap;
} vt_bin;

typedef struct {
    vitra_device *dev;
    vitra_pass_desc desc;
    int width, height, samples; // of the targets
    int tiles_x, tiles_y;
    vt_draw *draws;
    uint32_t ndraws, cap_draws;
    vt_tri **tri;               // every set-up triangle in submission order, pointing into blocks
    uint32_t ntris, cap_tris;
    vt_tri **blocks;            // the storage of the triangles (one block per assembly chunk)
    uint32_t *block_cap;        // each block's size in triangles: VT_BLOCK ones go back to the device
    uint32_t nblocks, cap_blocks;
    vt_bin *bins;               // [tiles_x * tiles_y]
    vitra_result error;
} vt_pass;

// A worker's tile: colour as BGRA8/RGBA8 words, depth as D32F bits or D24S8 words
typedef struct {
    int x0, y0, w, h;           // in pixels; w and h are VT_TILE except at the right and bottom
    uint32_t color[VT_TILE * VT_TILE * VT_MAX_SAMPLES];
    uint32_t depth[VT_TILE * VT_TILE * VT_MAX_SAMPLES];
} vt_tile;

struct vt_worker {
    int index;
    vt_tile tile;
};

// ---- the stages, each in its own file ----

// pool.c: runs fn(ctx, job, worker) for job = 0..count-1 on all workers, and returns when all are done
typedef void (*vt_job_fn)(void *ctx, uint32_t job, vt_worker *w);
vt_pool *vt_pool_create(vitra_device *dev, uint32_t threads);
void vt_pool_run(vt_pool *pool, uint32_t count, vt_job_fn fn, void *ctx);
void vt_pool_destroy(vt_pool *pool);

// vertex.c (V2): shades the vertices a draw uses. For a non-indexed draw, out[i] is vertex
// call.first + i; for an indexed one, the vertex index_out[i] names. Returns the triangles'
// vertex list (indices into out) through *list and *nlist. Both live in the device's caches
// and stay valid until the next call.
vitra_result vt_shade_vertices(vt_pass *pass, const vt_draw *d, vt_vertex **out, uint32_t **list, uint32_t *nlist);

// clip.c (V2): assembles triangles from `list` (3 per triangle for TRIANGLES, a strip for
// TRIANGLE_STRIP), clips them, culls them, applies the viewport, and sets up each one that is
// left. Runs in chunks on all workers, each into its own vt_tri_sink; then appends the chunks'
// triangles to pass->tri in order and bins them, so the result does not depend on the workers.
void vt_assemble(vt_pass *pass, uint32_t draw, const vt_vertex *verts, const uint32_t *list, uint32_t nlist);

typedef struct {                // set-up triangles of one chunk, in order
    vt_tri *tris;
    uint32_t n, cap;
    bool failed;                // out of memory
} vt_tri_sink;

// setup.c (V3): makes a vt_tri from three window-space vertices and appends it to `sink`
void vt_setup_triangle(vt_tri_sink *sink, const vt_pass *pass, uint32_t draw, const vt_wvertex *v0,
                       const vt_wvertex *v1, const vt_wvertex *v2, bool front);

// bin.c (V3): adds triangle `tri` to the bins of the tiles its bounding box touches
void vt_bin_triangle(vt_pass *pass, uint32_t tri);
void vt_bins_reset(vt_pass *pass);

// raster.c (V3): draws a tile's triangles into the worker's tile buffer
void vt_raster_tile(vt_pass *pass, uint32_t tile, vt_worker *w);

// fragment.c (V3 depth and writes; V4 adds stencil, blending, MSAA coverage): tests, shades, and
// writes one quad whose top-left pixel is at (lx, ly) in the tile; q->mask has the covered lanes,
// sample_mask[lane] holds per-sample coverage bits (bits 0..samples-1), and dzdx/dzdy step depth
// from pixel center to each MSAA sample position.
void vt_fragment_quad(const vt_pass *pass, const vt_draw *draw, vt_tile *tile, int lx, int ly,
                      vitra_fs_quad *q, const uint8_t sample_mask[4], float dzdx, float dzdy);

// texture.c (V5): vitra_sample_quad

// queue.c: waits for the queued submissions; stop also ends the submission thread
void vt_submitter_drain(vitra_device *dev, bool stop);

// queue.c: tile load and store, shared by raster.c
void vt_tile_load(vt_pass *pass, uint32_t tile, vt_tile *t);
void vt_tile_store(vt_pass *pass, vt_tile *t);

// resource.c
uint32_t vt_format_bpp(vitra_format f);
bool vt_format_is_depth(vitra_format f);
uint32_t vt_pack_color(vitra_format f, const float rgba[4]);   // BGRA8, RGBA8, R8, RG8 texels
void vt_texture_wrap(vitra_texture *t, vitra_device *dev, vitra_format f, int w, int h, void *data);  // an external texture

// validate.c
void vt_warn(const vitra_device *dev, const char *call, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

// virgl.c (Phase 21 step 4: optional VirtIO-GPU 3D backend)
void *vt_virgl_create(void);
void vt_virgl_destroy(void *gp);
void vt_virgl_buf_dirty(vitra_buffer *b);
void vt_virgl_buf_destroy(vitra_buffer *b);
void vt_virgl_tex_dirty(vitra_texture *t);
void vt_virgl_tex_dirty_rect(vitra_texture *t, int x, int y, int w, int h);
vitra_result vt_virgl_scanout(vitra_device *dev, vitra_texture *t);
vitra_result vt_virgl_flush(vitra_texture *t, int x, int y, int w, int h);
void vt_virgl_tex_destroy(vitra_texture *t);
void vt_virgl_smp_destroy(vitra_sampler *s);
void vt_virgl_pipe_destroy(vitra_pipeline *p);
bool vt_virgl_can_run_pass(vitra_device *dev, const vt_pass *p);
vitra_result vt_virgl_run_pass(vitra_device *dev, vt_pass *p);

#endif
