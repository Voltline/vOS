# Vitra A5: Implementation Plan

This is the working plan for Phase 21 step 1 (work-split step **A5**): the Vitra API and a tile-based software rasterizer on all harts. The roadmap ([architecture-and-roadmap.md](architecture-and-roadmap.md), Phase 21) says *what* Vitra is. This file says *how* it is built, in steps small enough for one round each, with the interfaces fixed up front so that two agents can build different steps at once.

Shaders in a vLang dialect, and their JIT, are A6 and not part of this plan. In A5, shaders are native functions: C functions, or vLang functions passed as function values (see "Shader ABI").

## 1. Goals and limits

**A5 is done when:**
- A C program and a vLang program draw a textured, depth-tested, spinning cube in a window of the window server, at 60 fps at 640x480 on AArch64 (HVF, `SMP=2`), and at a measured rate on RISC-V (TCG).
- The `vitra` smoke group passes on both architectures: unit tests of each stage, plus whole frames compared against reference images.
- `docs/vitra.md` documents the API, and the roadmap records the benchmark numbers.

**Not in A5:** the shader dialect and JIT (A6), GPU back ends (Phase 21 step 4), OpenGL ES, compute shaders, geometry or tessellation stages, sRGB render targets, float colour targets, anisotropic filtering, and occlusion queries. The API leaves room for them: every create call takes a description struct with a `struct_size` field.

**Performance targets** (AArch64, HVF, 2 harts, 640x480):

| Scene | Target |
|---|---|
| Clear and present | 1000+ fps (bounded by present) |
| 1 textured cube, depth, 4x MSAA off | 60 fps with < 4 ms of CPU per frame |
| 100k small triangles, flat colour | 1M+ triangles/s |
| Full-screen textured quad, bilinear | 150+ Mpixel/s |

## 2. Conventions

These hold everywhere and are not changed later without a note in work-split Messages.

- **Language:** the library is C11 (`-O2 -msimd`, the H1 flags), built with `vos-cc`, so the hot loops vectorise with RVV and NEON. No global mutable state: everything hangs off a `vitra_device`. The vLang module is a thin binding.
- **Names:** the public API uses `vitra_` and `VITRA_`. Internal functions and types use `vt_`. Each source file has a header comment saying what it does.
- **Coordinates:** clip space as in Vulkan and Direct3D. x and y run from -1 to 1 with **y up**, and z runs from **0 to 1**. The viewport maps to framebuffer pixels with the origin at the **top left**, y down. Pixel centres are at +0.5. Front faces are **counter-clockwise** by default.
- **Matrices:** `vitra_math.h` uses column-major `mat4`, column vectors, `v' = M * v` as in GLSL, and right-handed view space looking down -z. `vitra_perspective()` produces z in 0..1.
- **Fixed point:** after the viewport transform, x and y are 28.4 fixed point (4 subpixel bits; 16 is a later option). Edge functions use 64-bit intermediates. Targets are limited to 8192x8192.
- **Fill rule:** top-left, as in Direct3D and Vulkan. A pixel is covered when its centre is strictly inside, or on a top or left edge.
- **Formats:** colour targets are `VITRA_FORMAT_BGRA8` (the window server's layout, premultiplied when the target has alpha) and `VITRA_FORMAT_RGBA8`. Depth is `VITRA_FORMAT_D32F` or `VITRA_FORMAT_D24S8`. Textures are `RGBA8`, `BGRA8`, `R8`, and `RG8`.
- **Errors:** calls return `vitra_result` (`VITRA_OK` = 0, then `VITRA_ERROR_INVALID`, `_OUT_OF_MEMORY`, `_DEVICE_LOST`, `_TIMEOUT`, `_UNSUPPORTED`). With `VITRA_VALIDATE=1` in the environment, misuse is reported on stderr with the call's name.
- **Determinism:** the same commands give the same pixels however many workers there are. Triangles touching a tile are drawn in submission order, and no result depends on timing.

## 3. Files

Claude owns `user/vitra/` (work-split, Track A). Steps handed to Gemini name the files that move with them.

| Path | What |
|---|---|
| `user/vitra/include/vitra.h` | The public API (installed in the sysroot) |
| `user/vitra/include/vitra_math.h` | Header-only vectors, matrices, and quaternions |
| `user/vitra/src/internal.h` | Shared internal types (section 5) |
| `src/device.c` | Devices, workers, limits, `vitra_info` |
| `src/pool.c` | The worker pool: one thread per hart, job queues, barriers |
| `src/resource.c` | Buffers, textures, samplers, upload, mip generation |
| `src/pipeline.c` | Pipelines and vertex layouts |
| `src/cmd.c` | Command lists: recording into a compact byte stream |
| `src/queue.c` | Submission, fences, and running a pass through the stages |
| `src/vertex.c` | Vertex fetch, shader calls, the post-transform cache |
| `src/clip.c` | Primitive assembly, clipping, culling, viewport transform |
| `src/setup.c` | Triangle setup: edge functions, bounding boxes, interpolation planes |
| `src/bin.c` | Binning triangles into tiles |
| `src/raster.c` | Tile rasterization: coverage, quads, early depth |
| `src/fragment.c` | Depth and stencil, blending, colour masks, store |
| `src/msaa.c` | 4x coverage and resolve |
| `src/texture.c` | Sampling: addressing, filtering, LOD from quad derivatives |
| `src/present.c` | Swap chains: a window (libvosdisplay), `/dev/fb0`, offscreen |
| `src/validate.c` | Checks behind `VITRA_VALIDATE=1` |
| `user/vitra/vitra.vl` | The vLang module |
| `user/vitra/examples/` | `vitra_triangle.c`, `vitra_cube.c`, `vitra_obj.c`, `cube.vl` |
| `user/vitra/tests/` | `vitra_test.c` (unit tests) and `vitra_ref.c` (reference frames) |
| `tests/vitra/*.ppm` | Reference images, small (128x128 or 256x256) |

The Makefile builds `libvitra.a` into the sysroot next to `libvosdisplay.a`. Example programs go in `/usr/bin` and tests in `/usr/vos/bin`. `-lvitra` also needs `-lvosdisplay -lpthread`.

## 4. The API (`vitra.h`)

Objects are opaque handles created from a device. A description struct passed by pointer fixes everything about an object at creation time, as in Vulkan or WebGPU but much smaller.

```c
typedef struct vitra_device vitra_device;
typedef struct vitra_buffer vitra_buffer;          // vertices, indices, uniforms
typedef struct vitra_texture vitra_texture;        // also render targets and depth
typedef struct vitra_sampler vitra_sampler;
typedef struct vitra_pipeline vitra_pipeline;
typedef struct vitra_cmdlist vitra_cmdlist;
typedef struct vitra_swapchain vitra_swapchain;
typedef struct vitra_fence vitra_fence;

vitra_result vitra_device_create(const vitra_device_desc *d, vitra_device **out);  // d->workers: 0 = one per hart
void vitra_device_destroy(vitra_device *dev);
void vitra_info(vitra_device *dev, vitra_info_out *out);   // workers, SIMD, limits, version

// Resources: contents are copied in. Buffers and textures may also be mapped for writing
vitra_result vitra_buffer_create(vitra_device *, const vitra_buffer_desc *, const void *data, vitra_buffer **);
vitra_result vitra_buffer_write(vitra_buffer *, size_t offset, const void *data, size_t size);
vitra_result vitra_texture_create(vitra_device *, const vitra_texture_desc *, vitra_texture **);
vitra_result vitra_texture_write(vitra_texture *, int level, int x, int y, int w, int h, const void *px, size_t stride);
vitra_result vitra_texture_generate_mips(vitra_texture *);
vitra_result vitra_sampler_create(vitra_device *, const vitra_sampler_desc *, vitra_sampler **);

// Pipelines: shaders, vertex layout, topology, raster, depth/stencil, and blend state
vitra_result vitra_pipeline_create(vitra_device *, const vitra_pipeline_desc *, vitra_pipeline **);

// Command lists are recorded by one thread, then submitted; a list can be submitted again
vitra_result vitra_cmdlist_create(vitra_device *, vitra_cmdlist **);
void vitra_cmd_reset(vitra_cmdlist *);
void vitra_cmd_begin_pass(vitra_cmdlist *, const vitra_pass_desc *);   // targets, load/clear/store
void vitra_cmd_set_pipeline(vitra_cmdlist *, vitra_pipeline *);
void vitra_cmd_set_vertex_buffer(vitra_cmdlist *, int slot, vitra_buffer *, size_t offset);
void vitra_cmd_set_index_buffer(vitra_cmdlist *, vitra_buffer *, size_t offset, vitra_index_type);
void vitra_cmd_set_uniforms(vitra_cmdlist *, int slot, const void *data, size_t size);  // copied into the list
void vitra_cmd_set_texture(vitra_cmdlist *, int slot, vitra_texture *, vitra_sampler *);
void vitra_cmd_set_viewport(vitra_cmdlist *, float x, float y, float w, float h, float zmin, float zmax);
void vitra_cmd_set_scissor(vitra_cmdlist *, int x, int y, int w, int h);
void vitra_cmd_set_stencil_ref(vitra_cmdlist *, uint32_t ref);
void vitra_cmd_draw(vitra_cmdlist *, uint32_t vertices, uint32_t instances, uint32_t first, uint32_t first_instance);
void vitra_cmd_draw_indexed(vitra_cmdlist *, uint32_t indices, uint32_t instances, uint32_t first, int32_t base, uint32_t first_instance);
void vitra_cmd_end_pass(vitra_cmdlist *);
void vitra_cmd_copy_texture(vitra_cmdlist *, vitra_texture *src, vitra_texture *dst);  // same size and format

vitra_result vitra_submit(vitra_device *, vitra_cmdlist *const *lists, int n, vitra_fence *signal);
vitra_result vitra_fence_create(vitra_device *, vitra_fence **);
vitra_result vitra_fence_wait(vitra_fence *, uint64_t timeout_ns);

// Swap chains: VITRA_SURFACE_WINDOW (a vos_display window), _FRAMEBUFFER (/dev/fb0), _OFFSCREEN
vitra_result vitra_swapchain_create(vitra_device *, const vitra_swapchain_desc *, vitra_swapchain **);
vitra_result vitra_swapchain_acquire(vitra_swapchain *, vitra_texture **target);  // waits for a free buffer
vitra_result vitra_swapchain_present(vitra_swapchain *);  // after the frame's submit; paced by frame callbacks
vitra_result vitra_swapchain_resize(vitra_swapchain *, int w, int h);
```

Every `*_desc` starts with `uint32_t struct_size`. A field the caller leaves out (a shorter struct) takes its default, so old programs keep working when fields are added. Each destroy call is `vitra_X_destroy`. Destroying an object that a pending submit uses waits for that submit.

Submission is synchronous in V1–V3, which makes debugging simple: `vitra_submit` returns when the work is done, and the fence is already signalled. From V6 it may return early while the workers keep going. The API means the same either way.

## 5. Inside: how a frame runs

```
record (app thread)    submit                         per tile (workers, in parallel)
-------------------    -----------------------------  --------------------------------
cmd stream  ------->   vertex jobs: fetch + VS   -->  rasterize the tile's triangles
                       (chunks of 256 vertices)       in order: coverage, quads,
                       assembly, clip, cull,           early Z, FS, depth/stencil,
                       viewport, setup, bin            blend into the tile buffer
                       (per worker, then merged       store the tile (and resolve)
                        in submission order)
```

- **Passes.** The work in a pass between `begin_pass` and `end_pass` runs in two phases: front end (vertices to binned triangles) and back end (tiles). A pass's draws are binned first, then all tiles run. Large passes may flush early when bins fill (V6).
- **Tiles** are 64x64 pixels. A tile's colour and depth live in a worker-local tile buffer (16 KiB + 16 KiB, in cache) from its first triangle to its store. `load` reads the target into it, `clear` fills it, and `store` writes it back.
- **The worker pool** (`pool.c`) starts one thread per hart (`sched_getaffinity`), less one, because the submitting thread works too. Jobs are taken from an atomic counter (vertex chunks, then tiles in a row-major order), and barriers separate the phases. The pool uses futex-backed waits and no spinning when idle.

Internal types (`internal.h`), fixed in V1 so that V2–V5 can be written in parallel:

```c
#define VT_MAX_VARYINGS 16          // floats passed from the vertex to the fragment shader
#define VT_TILE 64

typedef struct {                    // a vertex after the vertex shader
    float pos[4];                   // clip space
    float var[VT_MAX_VARYINGS];
} vt_vertex;

typedef struct {                    // a triangle after setup, as the tile rasterizer reads it
    int32_t x[3], y[3];             // 28.4 window coordinates
    int32_t minx, miny, maxx, maxy; // the bounding box in pixels, clipped to the scissor
    int64_t a[3], b[3], c[3];       // edge functions e(x,y) = a*x + b*y + c, top-left bias in c
    float zplane[3];                // z = zplane[0] + zplane[1]*x + zplane[2]*y
    float wplane[3];                // 1/w plane, for perspective correction
    float vplane[VT_MAX_VARYINGS][3]; // each varying/w as a plane
    uint32_t nvar;
    uint32_t draw;                  // index into the pass's draw table (pipeline, bindings)
    uint8_t front;                  // facing, for stencil and gl_FrontFacing
} vt_tri;

typedef struct {                    // one tile's list of triangles, in submission order
    uint32_t *tri;                  // indices into the pass's triangle array
    uint32_t count, cap;
} vt_bin;
```

The planes are made once per triangle in setup, so the rasterizer evaluates each attribute with two multiply-adds per pixel, and the fragment shader gets ready values.

## 6. Shader ABI (A5)

Vertex shaders run one vertex at a time. Fragment shaders run a **quad** of 2x2 pixels at a time, in SoA form: four lanes per value. Quads give the derivatives that mipmapping needs, and SoA is the shape the A6 JIT will produce.

```c
typedef struct {
    const void *uniforms[VITRA_MAX_UNIFORM_SLOTS];      // 4 slots, as set_uniforms copied them
    const vitra_texture *tex[VITRA_MAX_TEXTURES];       // 8 slots
    const vitra_sampler *smp[VITRA_MAX_TEXTURES];
} vitra_bindings;

typedef void (*vitra_vertex_fn)(void *user, const vitra_bindings *b,
                                const float *const *attrs,   // per vertex attribute: its components, as floats
                                uint32_t vertex_index, uint32_t instance_index,
                                float *pos,                  // out: clip-space x, y, z, w
                                float *varyings);            // out: nvaryings floats

typedef struct {
    float x[4], y[4], z[4];          // window position of each pixel's centre (or sample), and depth
    float var[VITRA_MAX_VARYINGS][4];// perspective-correct varyings
    uint32_t mask;                   // bit i: lane i is covered (the others still run, for derivatives)
    uint32_t front;                  // 1 if the triangle faces the viewer
} vitra_fs_quad;

typedef struct {
    float color[4][4];               // rgba, by lane; 0..1, clamped when stored
    float depth[4];                  // written only if the pipeline says the shader writes depth
    uint32_t discard;                // bit i: drop lane i
} vitra_fs_out;

typedef void (*vitra_fragment_fn)(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out);

// For fragment shaders: samples four texture coordinates of one quad, with the LOD from their differences
void vitra_sample_quad(const vitra_texture *t, const vitra_sampler *s, const float u[4], const float v[4], float out[4][4]);
```

The pipeline description holds `vertex_fn`, `fragment_fn`, `user` (passed as the first argument), and `nvaryings`. The first argument, `user`, matches vLang's function-value ABI ([vLang docs/abi.md](../../vLang/docs/abi.md), section 6): a function value is an object whose first field is the code address, and calling it is `code(object, args...)`. So `vitra.vl` passes a vLang function's object as `user` and its code address as the function. vLang shaders work in A5 without compiler changes, though they run more slowly than C ones.

## 7. Steps

Each step is one round unless it says otherwise. Each round is committed and tested on both architectures, and the `vitra` smoke group grows with each step. **Owner** is a suggestion; "Gemini" means the step is handed over with its files.

| Step | Work | Depends on | Owner |
|---|---|---|---|
| **V1** | *Done (9e044fc).* **The contract.** `vitra.h`, `vitra_math.h`, and `internal.h` as in sections 4–6, complete. Skeleton `device.c`, `pool.c`, `resource.c`, `cmd.c`, `queue.c`, and `present.c` with a working clear: begin_pass with clear, end_pass storing to an offscreen texture or a window swap chain. `vitra_info`. The Makefile, `libvitra.a`, and the `vitra` smoke group with its first tests: clear colours, a texture round trip, and the swap chain in a window. | — | Claude |
| **V2** | *Done by Claude with V3 (9e044fc); the post-transform cache became "shade each vertex of the index range once".* **Math and the front end.** `vitra_math.h` done and tested (vectors, `mat4` multiply, inverse, `perspective`, `look_at`, `rotate`, quaternions). `vertex.c`: vertex fetch for `FLOAT1–4`, `UNORM8x4`, and `UINT16x2`, strides and instancing, the shader call, and a 32-entry post-transform cache for indexed draws. `clip.c`: triangle lists and strips, near and far clipping in homogeneous space (Sutherland–Hodgman on z >= 0 and z <= w), a guard band for x and y (clip only what would overflow 28.4), back- and front-face culling, and the viewport transform. Tests: clipping cases, culling, strips, and the cache's hit counts. | V1 | Gemini |
| **V3** | *Done (9e044fc); the 8x8 block test and the flat-colour path are still open, and belong with V4, which owns `raster.c`.* **The rasterizer core.** `setup.c` (edge functions, top-left bias, bounding boxes, planes), `bin.c` (per-worker bins merged in order), and `raster.c`: per tile, 8x8 blocks tested against the three edges (all out, all in, or partly in), then 2x2 quads. Depth test and write (`D32F`, all compare functions), early Z when the shader does not write depth or discard, and perspective-correct varyings. A flat-colour fragment shader path without per-quad calls, for speed. The triangle example (C) and a first benchmark. Tests: the fill rule (shared edges draw each pixel once), depth order, interpolation, and a reference triangle image. | V1, V2 | Claude |
| **V4** | **Fragment operations.** `fragment.c`: blending (all factors: zero, one, src/dst colour and alpha and their inverses, constant; operations add, subtract, reverse subtract, min, max), colour write masks, the scissor, and stencil on `D24S8` (compare functions, the six operations, front and back state, the reference). Premultiplied output for `BGRA8` window targets. `msaa.c`: 4x MSAA with the standard sample positions, coverage per sample, shading once per pixel, and resolve at store time. Tests: a blend table checked against exact values, stencil masking, and MSAA edge coverage. | V3 | Gemini |
| **V5** | **Textures.** `texture.c`: addressing (repeat, clamp to edge, mirrored repeat), nearest and bilinear filtering, mipmaps (generation in `resource.c` with a box filter), LOD from quad derivatives, trilinear filtering, and `vitra_sample_quad`. SIMD for bilinear sampling under `-msimd`. Tests: exact texel values at known coordinates, LOD selection on a tilted plane, and a reference image of a checkerboard in perspective. | V3 | Gemini |
| **V6** | *Mostly done (376e42d, 9f3fc22, a816fad): incremental edges and planes, parallel vertex shading, clipping, and setup, per-frame memory kept on the device, a pool that does not wait for idle helpers, asynchronous submit, `-msimd` on AArch64 only, and the roadmap numbers. Still open: early bin flushes, row-span fast paths, and multi-buffer pacing.* **Speed and pacing.** Profile with `vprof`. Asynchronous submit (fences signalled by the workers), bins flushed early when large, row-span fast paths for fully covered 8x8 blocks, SIMD in the hot loops, and frame pacing on window frame callbacks with two or three buffers. Record the numbers of section 1 in the roadmap. | V3–V5 | Claude |
| **V7** | *Done (07d45e6, 03b176c, fae1004, 33543a2), but for the overlay as a Vitra-drawn glyph quad, which wants V5.* **vLang and examples.** `vitra.vl` (handles as classes, `defer`-friendly destroy, shaders as vLang function values), `vitra_cube.c` and `cube.vl` (a textured spinning cube), `vitra_obj.c` (an OBJ model viewer with orbit controls), and a frame-time overlay drawn as a textured quad from a FreeType glyph atlas. Add them to the Dock. | V5, V6 | Claude |
| **V8** | **Conformance and docs.** More reference scenes (a sphere with lighting, alpha-blended layers, an MSAA edge, a mip chain), a checker that compares images with a tolerance (per channel ±2, at most 0.1% of pixels different) and writes a diff image on failure, and `docs/vitra.md` (API guide and examples). Validation messages for every misuse the tests found. | V7 | Gemini |

Steps that can run at the same time: after V1, **V2** (Gemini) runs alongside Claude's V3 work on setup and binning, since V3 can start with a hand-written test vertex stream. After V3, **V4** and **V5** (both Gemini, one after the other) run alongside Claude's **V6**. V7 and V8 overlap at the end.

## 8. Tests

- **Unit tests** (`vitra_test`, one binary, `vitra_test NAME` runs one): each step adds its own, named after the stage (`clip_near`, `fill_rule_shared_edge`, `blend_table`, and so on). Each prints `[TEST] vitra NAME: PASS`.
- **Reference frames** (`vitra_ref SCENE OUT.ppm`): fixed scenes at 128x128 or 256x256, rendered offscreen, then compared with `tests/vitra/SCENE.ppm` by the smoke script on the host. A new reference image is added only after someone has looked at it. The commit says so.
- **Determinism:** the reference scenes also run with `VITRA_WORKERS=1` and `VITRA_WORKERS=4`, and the outputs must be the same bytes.
- **Window:** the gui smoke group opens `vitra_triangle` in a window and checks the triangle's colour on the screen, as it does for SDL.
- **Speed:** `vitra_bench` prints frames per second and triangles per second for the scenes of section 1. It is not part of the pass or fail result.

## 9. Ownership and coordination

- `user/vitra/` is Claude's (Track A). When a step is handed to Gemini, its files are Gemini's until that step lands. The step's row above lists them: V2 `vertex.c`, `clip.c`, `vitra_math.h`; V4 `fragment.c`, `msaa.c`; V5 `texture.c` and the mip code in `resource.c`; V8 `tests/vitra/` and `docs/vitra.md`.
- `vitra.h` and `internal.h` change only through a line in work-split Messages, because both agents compile against them. Additions that keep old code working (a field at the end of a desc, a new function) need only a note after the fact.
- Each step's commit message names the step (`Vitra V2: ...`) and lists the tests it adds.
- If a step finds the plan wrong (an interface that does not work, a target that cannot be met), it says so in Messages before changing the interface, and this file is updated in the same commit as the change.
