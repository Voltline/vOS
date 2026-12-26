// vitra.h - Vitra, vOS's rendering API: devices, buffers, textures, pipelines, command lists,
// and swap chains, drawn by a tile-based software rasterizer on all harts.
// docs/vitra-plan.md has the design: conventions (section 2), this API (4), and shaders (6).
#ifndef VITRA_H
#define VITRA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VITRA_VERSION 1

#define VITRA_MAX_VARYINGS 16        // floats from the vertex to the fragment shader
#define VITRA_MAX_ATTRIBUTES 8
#define VITRA_MAX_VERTEX_BUFFERS 4
#define VITRA_MAX_UNIFORM_SLOTS 4
#define VITRA_MAX_UNIFORM_SIZE 4096  // bytes per set_uniforms
#define VITRA_MAX_TEXTURES 8
#define VITRA_MAX_TARGET_SIZE 8192

typedef enum {
    VITRA_OK = 0,
    VITRA_ERROR_INVALID = -1,        // a bad argument or a call in the wrong state
    VITRA_ERROR_OUT_OF_MEMORY = -2,
    VITRA_ERROR_DEVICE_LOST = -3,    // the window or display went away
    VITRA_ERROR_TIMEOUT = -4,
    VITRA_ERROR_UNSUPPORTED = -5,    // valid, but not implemented yet
} vitra_result;

typedef struct vitra_device vitra_device;
typedef struct vitra_buffer vitra_buffer;
typedef struct vitra_texture vitra_texture;
typedef struct vitra_sampler vitra_sampler;
typedef struct vitra_pipeline vitra_pipeline;
typedef struct vitra_cmdlist vitra_cmdlist;
typedef struct vitra_swapchain vitra_swapchain;
typedef struct vitra_fence vitra_fence;
typedef struct vitra_shader vitra_shader;

// ---- devices ----

typedef struct {
    uint32_t struct_size;
    uint32_t workers;                // threads that draw; 0: one per hart ($VITRA_WORKERS overrides)
    uint32_t flags;                  // VITRA_DEVICE_VALIDATE: report misuse on stderr (also $VITRA_VALIDATE=1)
} vitra_device_desc;

#define VITRA_DEVICE_VALIDATE 1u

typedef struct {
    uint32_t version;                // VITRA_VERSION
    uint32_t workers;
    uint32_t simd;                   // 1 if built with vector instructions (RVV or NEON)
    uint32_t max_target_size;
    uint32_t tile_size;              // pixels per tile side
    const char *renderer;            // "vitra software rasterizer (riscv64, rvv)" and the like
} vitra_info_out;

vitra_result vitra_device_create(const vitra_device_desc *d, vitra_device **out);
void vitra_device_destroy(vitra_device *dev);
void vitra_info(vitra_device *dev, vitra_info_out *out);
// 1 if passes run on the GPU (VirtIO-GPU 3D), 0 for the software rasterizer
int vitra_device_gpu(vitra_device *dev);
const char *vitra_result_name(vitra_result r);

// ---- buffers ----

#define VITRA_BUFFER_VERTEX 1u
#define VITRA_BUFFER_INDEX 2u
#define VITRA_BUFFER_UNIFORM 4u

typedef struct {
    uint32_t struct_size;
    size_t size;
    uint32_t usage;                  // VITRA_BUFFER_* bits
} vitra_buffer_desc;

// data may be NULL (the buffer starts zeroed)
vitra_result vitra_buffer_create(vitra_device *dev, const vitra_buffer_desc *d, const void *data, vitra_buffer **out);
vitra_result vitra_buffer_write(vitra_buffer *b, size_t offset, const void *data, size_t size);
void vitra_buffer_destroy(vitra_buffer *b);

// ---- textures and samplers ----

typedef enum {
    VITRA_FORMAT_NONE = 0,
    VITRA_FORMAT_BGRA8,              // 0xAARRGGBB in a uint32_t: the window server's layout
    VITRA_FORMAT_RGBA8,              // bytes R, G, B, A
    VITRA_FORMAT_R8,
    VITRA_FORMAT_RG8,
    VITRA_FORMAT_D32F,               // depth, a float
    VITRA_FORMAT_D24S8,              // depth in the low 24 bits (unorm), stencil in the high 8
} vitra_format;

#define VITRA_TEXTURE_SAMPLED 1u     // fragment shaders read it
#define VITRA_TEXTURE_TARGET 2u      // a colour target of passes
#define VITRA_TEXTURE_DEPTH 4u       // a depth (and stencil) target
// On the GPU backend: the texture lives only on the GPU. Passes never read it back, so the CPU
// copy goes stale and vitra_texture_read fails; for intermediate targets (blur buffers).
#define VITRA_TEXTURE_GPU_ONLY 8u
// On the GPU backend: the texture may be shown on the screen with vitra_texture_scanout
#define VITRA_TEXTURE_SCANOUT 16u

typedef struct {
    uint32_t struct_size;
    vitra_format format;
    int width, height;
    int levels;                      // mip levels; 0: the full chain
    int samples;                     // 1, or 4 for MSAA targets
    uint32_t usage;                  // VITRA_TEXTURE_* bits
} vitra_texture_desc;

vitra_result vitra_texture_create(vitra_device *dev, const vitra_texture_desc *d, vitra_texture **out);
// Copies w x h texels into level `level` at (x, y); stride is bytes per source row (0: packed)
// A colour texture over memory the caller owns (one level, one sample, rows tightly packed),
// for example a window's canvas. The memory must outlive the texture; destroy frees only the handle.
vitra_result vitra_texture_create_external(vitra_device *dev, vitra_format format, int width, int height,
                                           void *pixels, vitra_texture **out);
vitra_result vitra_texture_write(vitra_texture *t, int level, int x, int y, int w, int h, const void *px, size_t stride);
// Copies texels out (level 0 of single-sampled textures), for tests and screenshots
vitra_result vitra_texture_read(vitra_texture *t, int level, int x, int y, int w, int h, void *px, size_t stride);
vitra_result vitra_texture_generate_mips(vitra_texture *t);   // from level 0, a box filter
// The caller changed a rectangle of an external texture's memory: the GPU copy gets only that
vitra_result vitra_texture_touch(vitra_texture *t, int x, int y, int w, int h);
void vitra_texture_size(const vitra_texture *t, int *width, int *height);
vitra_format vitra_texture_format(const vitra_texture *t);
void vitra_texture_destroy(vitra_texture *t);

typedef enum { VITRA_FILTER_NEAREST = 0, VITRA_FILTER_LINEAR } vitra_filter;
typedef enum { VITRA_ADDRESS_REPEAT = 0, VITRA_ADDRESS_CLAMP, VITRA_ADDRESS_MIRROR } vitra_address;

typedef struct {
    uint32_t struct_size;
    vitra_filter mag, min, mip;      // mip NEAREST with max_lod 0 turns mipmapping off
    vitra_address u, v;
    float min_lod, max_lod, lod_bias;// max_lod 0 in a zeroed desc means "all levels"
} vitra_sampler_desc;

vitra_result vitra_sampler_create(vitra_device *dev, const vitra_sampler_desc *d, vitra_sampler **out);
void vitra_sampler_destroy(vitra_sampler *s);

// ---- shaders (docs/vitra-plan.md section 6) ----

typedef struct {
    const void *uniforms[VITRA_MAX_UNIFORM_SLOTS];
    const vitra_texture *tex[VITRA_MAX_TEXTURES];
    const vitra_sampler *smp[VITRA_MAX_TEXTURES];
} vitra_bindings;

// One vertex: attrs[i] points at attribute i's components as floats. Writes the clip-space
// position (x, y, z, w) and nvaryings floats.
typedef void (*vitra_vertex_fn)(void *user, const vitra_bindings *b, const float *const *attrs,
                                uint32_t vertex_index, uint32_t instance_index, float *pos, float *varyings);

typedef struct {
    float x[4], y[4], z[4];          // pixel centres in window coordinates, and depth, by lane
    float var[VITRA_MAX_VARYINGS][4];// perspective-correct varyings, by lane
    uint32_t mask;                   // bit i: lane i is covered (all lanes run, for derivatives)
    uint32_t front;                  // 1 if the triangle faces the viewer
} vitra_fs_quad;

typedef struct {
    float color[4][4];               // [channel r g b a][lane], 0..1
    float depth[4];                  // used only with VITRA_PIPELINE_WRITES_DEPTH
    uint32_t discard;                // bit i: drop lane i
} vitra_fs_out;

// A 2x2 quad: lanes 0 1 on the top row, 2 3 below
typedef void (*vitra_fragment_fn)(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out);

// Samples one quad's four coordinates; the LOD comes from their differences. out[lane][rgba]
void vitra_sample_quad(const vitra_texture *t, const vitra_sampler *s, const float u[4], const float v[4], float out[4][4]);

// Runtime Vitra Shader Language (.vsl) compilation via /usr/bin/vslc + /usr/bin/clang + dlopen.
// Requires a dynamically linked executable; returns VITRA_ERROR_UNSUPPORTED if dlopen fails.
vitra_result vitra_shader_compile(vitra_device *dev, const char *vsl_source, vitra_shader **out);
vitra_vertex_fn vitra_shader_vertex(const vitra_shader *s);
vitra_fragment_fn vitra_shader_fragment(const vitra_shader *s);
uint32_t vitra_shader_nvaryings(const vitra_shader *s);
uint32_t vitra_shader_flags(const vitra_shader *s);
void vitra_shader_destroy(vitra_shader *s);
// Registers optional GPU TGSI IR strings for a (vertex, fragment) shader pair (called automatically by vslc output).
void vitra_register_shader_ir(vitra_vertex_fn vs, vitra_fragment_fn fs, const char *vs_tgsi, const char *fs_tgsi);

// ---- pipelines ----

typedef enum {
    VITRA_ATTR_NONE = 0,
    VITRA_ATTR_FLOAT1, VITRA_ATTR_FLOAT2, VITRA_ATTR_FLOAT3, VITRA_ATTR_FLOAT4,
    VITRA_ATTR_UNORM8X4,             // 4 bytes as 0..1
    VITRA_ATTR_UINT16X2,             // 2 uint16 as floats
} vitra_attr_format;

typedef struct {
    vitra_attr_format format;
    uint32_t buffer;                 // vertex buffer slot
    uint32_t offset;                 // bytes into each vertex
} vitra_attribute;

typedef struct {
    uint32_t stride;                 // bytes per vertex (or per instance)
    uint32_t per_instance;           // 1: advance once per instance
} vitra_vertex_buffer_layout;

typedef enum { VITRA_TRIANGLES = 0, VITRA_TRIANGLE_STRIP } vitra_topology;
typedef enum { VITRA_CULL_NONE = 0, VITRA_CULL_BACK, VITRA_CULL_FRONT } vitra_cull;
typedef enum { VITRA_CCW = 0, VITRA_CW } vitra_front_face;
typedef enum {
    VITRA_COMPARE_ALWAYS = 0, VITRA_COMPARE_NEVER, VITRA_COMPARE_LESS, VITRA_COMPARE_LESS_EQUAL,
    VITRA_COMPARE_EQUAL, VITRA_COMPARE_GREATER, VITRA_COMPARE_GREATER_EQUAL, VITRA_COMPARE_NOT_EQUAL,
} vitra_compare;
typedef enum {
    VITRA_STENCIL_KEEP = 0, VITRA_STENCIL_ZERO, VITRA_STENCIL_REPLACE, VITRA_STENCIL_INCR_CLAMP,
    VITRA_STENCIL_DECR_CLAMP, VITRA_STENCIL_INVERT, VITRA_STENCIL_INCR_WRAP, VITRA_STENCIL_DECR_WRAP,
} vitra_stencil_op;
typedef enum {
    VITRA_BLEND_ZERO = 0, VITRA_BLEND_ONE, VITRA_BLEND_SRC_COLOR, VITRA_BLEND_ONE_MINUS_SRC_COLOR,
    VITRA_BLEND_DST_COLOR, VITRA_BLEND_ONE_MINUS_DST_COLOR, VITRA_BLEND_SRC_ALPHA,
    VITRA_BLEND_ONE_MINUS_SRC_ALPHA, VITRA_BLEND_DST_ALPHA, VITRA_BLEND_ONE_MINUS_DST_ALPHA,
    VITRA_BLEND_CONSTANT, VITRA_BLEND_ONE_MINUS_CONSTANT,
} vitra_blend_factor;
typedef enum { VITRA_BLEND_ADD = 0, VITRA_BLEND_SUBTRACT, VITRA_BLEND_REVERSE_SUBTRACT, VITRA_BLEND_MIN, VITRA_BLEND_MAX } vitra_blend_op;

typedef struct {
    vitra_compare compare;
    vitra_stencil_op fail, depth_fail, pass;
} vitra_stencil_face;

#define VITRA_PIPELINE_WRITES_DEPTH 1u   // the fragment shader writes out->depth
#define VITRA_PIPELINE_DISCARDS 2u       // the fragment shader may set out->discard

#define VITRA_WRITE_R 1u
#define VITRA_WRITE_G 2u
#define VITRA_WRITE_B 4u
#define VITRA_WRITE_A 8u
#define VITRA_WRITE_ALL 15u

typedef struct {
    uint32_t struct_size;
    vitra_vertex_fn vertex_fn;
    vitra_fragment_fn fragment_fn;
    void *user;                      // the first argument of both shaders
    uint32_t nvaryings;
    uint32_t flags;                  // VITRA_PIPELINE_* bits
    vitra_attribute attributes[VITRA_MAX_ATTRIBUTES];   // up to the first VITRA_ATTR_NONE
    vitra_vertex_buffer_layout buffers[VITRA_MAX_VERTEX_BUFFERS];
    vitra_topology topology;
    vitra_cull cull;
    vitra_front_face front_face;
    // Depth and stencil (with a depth target)
    uint32_t depth_test, depth_write;
    vitra_compare depth_compare;     // ALWAYS in a zeroed desc; set LESS for the usual test
    uint32_t stencil_test;
    vitra_stencil_face stencil_front, stencil_back;
    uint8_t stencil_read_mask, stencil_write_mask;   // 0 in a zeroed desc means 0xff
    // Blending: out = src * src_factor (op) dst * dst_factor, for colour and alpha
    uint32_t blend;
    vitra_blend_factor src_color, dst_color, src_alpha, dst_alpha;
    vitra_blend_op color_op, alpha_op;
    float blend_constant[4];
    uint32_t write_mask;             // VITRA_WRITE_* bits; 0 in a zeroed desc means ALL
    int samples;                     // must match the pass's targets; 0 means 1
} vitra_pipeline_desc;

vitra_result vitra_pipeline_create(vitra_device *dev, const vitra_pipeline_desc *d, vitra_pipeline **out);
void vitra_pipeline_destroy(vitra_pipeline *p);

// ---- passes and command lists ----

typedef enum { VITRA_LOAD_KEEP = 0, VITRA_LOAD_CLEAR, VITRA_LOAD_DONT_CARE } vitra_load;
typedef enum { VITRA_STORE_KEEP = 0, VITRA_STORE_DONT_CARE } vitra_store;

typedef struct {
    uint32_t struct_size;
    vitra_texture *color;            // may be NULL for a depth-only pass
    vitra_load color_load;
    vitra_store color_store;
    float clear_color[4];            // r g b a, 0..1
    vitra_texture *resolve;          // with an MSAA colour target: the single-sampled result
    vitra_texture *depth;            // may be NULL
    vitra_load depth_load;
    vitra_store depth_store;
    float clear_depth;
    uint32_t clear_stencil;
} vitra_pass_desc;

typedef enum { VITRA_INDEX_U16 = 0, VITRA_INDEX_U32 } vitra_index_type;

vitra_result vitra_cmdlist_create(vitra_device *dev, vitra_cmdlist **out);
void vitra_cmdlist_destroy(vitra_cmdlist *l);
// Errors while recording are kept and returned by vitra_submit
void vitra_cmd_reset(vitra_cmdlist *l);
void vitra_cmd_begin_pass(vitra_cmdlist *l, const vitra_pass_desc *pass);
void vitra_cmd_set_pipeline(vitra_cmdlist *l, vitra_pipeline *p);
void vitra_cmd_set_vertex_buffer(vitra_cmdlist *l, int slot, vitra_buffer *b, size_t offset);
void vitra_cmd_set_index_buffer(vitra_cmdlist *l, vitra_buffer *b, size_t offset, vitra_index_type type);
void vitra_cmd_set_uniforms(vitra_cmdlist *l, int slot, const void *data, size_t size);   // copied
void vitra_cmd_set_texture(vitra_cmdlist *l, int slot, vitra_texture *t, vitra_sampler *s);
// The viewport defaults to the whole target and depth 0..1; the scissor to the whole target
void vitra_cmd_set_viewport(vitra_cmdlist *l, float x, float y, float w, float h, float zmin, float zmax);
void vitra_cmd_set_scissor(vitra_cmdlist *l, int x, int y, int w, int h);
void vitra_cmd_set_stencil_ref(vitra_cmdlist *l, uint32_t ref);
void vitra_cmd_draw(vitra_cmdlist *l, uint32_t vertices, uint32_t instances, uint32_t first, uint32_t first_instance);
void vitra_cmd_draw_indexed(vitra_cmdlist *l, uint32_t indices, uint32_t instances, uint32_t first,
                            int32_t base_vertex, uint32_t first_instance);
void vitra_cmd_end_pass(vitra_cmdlist *l);
void vitra_cmd_copy_texture(vitra_cmdlist *l, vitra_texture *src, vitra_texture *dst);   // same size and format, outside passes

// ---- submission ----

// Runs the lists in order. Without a fence the call returns when the targets hold the result.
// With one, the work is queued and the call returns at once: the fence is signalled when it has
// finished, and vitra_fence_wait then returns its result. Until then the lists, the resources
// they name, and the targets must not change (a second submit waits for the first).
vitra_result vitra_submit(vitra_device *dev, vitra_cmdlist *const *lists, int n, vitra_fence *signal);
vitra_result vitra_fence_create(vitra_device *dev, vitra_fence **out);
// Waits for the fence. Returns the result of the submission that signalled it, or
// VITRA_ERROR_TIMEOUT if the time ran out. UINT64_MAX: forever.
vitra_result vitra_fence_wait(vitra_fence *f, uint64_t timeout_ns);
int vitra_fence_signalled(vitra_fence *f);
void vitra_fence_reset(vitra_fence *f);
void vitra_fence_destroy(vitra_fence *f);

// ---- direct scanout (GPU backend only) ----

// Shows a VITRA_TEXTURE_SCANOUT colour texture on the screen in place of /dev/fb0, until
// vitra_texture_scanout(dev, NULL), the texture's destruction, or the device's. Software
// devices return VITRA_ERROR_UNSUPPORTED.
vitra_result vitra_texture_scanout(vitra_device *dev, vitra_texture *t);
// Sends a rectangle of the texture on the screen to the display, after the passes drawing it
vitra_result vitra_texture_flush(vitra_texture *t, int x, int y, int w, int h);

// ---- swap chains ----

typedef enum {
    VITRA_SURFACE_OFFSCREEN = 0,     // textures only; read them with vitra_texture_read
    VITRA_SURFACE_WINDOW,            // a window of the window server (vos_display.h)
    VITRA_SURFACE_FRAMEBUFFER,       // /dev/fb0, the whole screen, without a window server
} vitra_surface;

typedef struct {
    uint32_t struct_size;
    vitra_surface surface;
    void *window;                    // VITRA_SURFACE_WINDOW: a vd_window *; the program handles its events
    int width, height;               // OFFSCREEN only; the others take the window's or screen's size
    uint32_t buffers;                // OFFSCREEN: how many textures to rotate through (0: 2)
} vitra_swapchain_desc;

vitra_result vitra_swapchain_create(vitra_device *dev, const vitra_swapchain_desc *d, vitra_swapchain **out);
// The texture to draw the next frame into (BGRA8, VITRA_TEXTURE_TARGET); waits for a free one
vitra_result vitra_swapchain_acquire(vitra_swapchain *sc, vitra_texture **target);
// Shows the last acquired texture; call after the frame's vitra_submit has finished
vitra_result vitra_swapchain_present(vitra_swapchain *sc);
// After the window was resized (VD_CONFIGURE and vd_resize), or for OFFSCREEN
vitra_result vitra_swapchain_resize(vitra_swapchain *sc, int width, int height);
void vitra_swapchain_destroy(vitra_swapchain *sc);

#ifdef __cplusplus
}
#endif
#endif
