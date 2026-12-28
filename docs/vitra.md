# Vitra API & Architecture Guide

**Vitra** is vOS's first-party tile-based software 3D rendering library (`libvitra.a`, C header `<vitra.h>`, math helpers `<vitra_math.h>`, and vLang binding `vitra.vl`). It renders into offscreen textures, `vdisplay` windows, or `/dev/fb0` using all online harts via `sched_getaffinity`.

## Conventions

- **Coordinate system:** Clip space matches Vulkan/Direct3D (`x, y ∈ [-1, 1]` with **y up**, `z ∈ [0, 1]`). Viewport maps to window pixels with origin at the **top left**, pixel centers at `+0.5`, **counter-clockwise** front faces by default.
- **Matrices:** `<vitra_math.h>` uses column-major `mat4` (`v' = M * v`), right-handed view space looking down `-z`.
- **Fixed point & fill rule:** Viewport-transformed vertices use **28.4 fixed point** with **top-left fill rule** and 64-bit edge intermediates. Targets are limited to `8192 × 8192`.
- **Formats:** Color targets: `VITRA_FORMAT_BGRA8` (window server native), `VITRA_FORMAT_RGBA8`. Depth/stencil: `VITRA_FORMAT_D32F`, `VITRA_FORMAT_D24S8` (low 24 bits depth, high 8 bits stencil). Sampled textures: `BGRA8`, `RGBA8`, `RG8`, `R8`.
- **Determinism:** Triangles touching a tile are binned and rasterized in submission order regardless of worker count.

## Linking

- **C / C++:** link with `-lvitra -lvosdisplay -lpthread -lm` (headers installed in `/usr/include/vitra.h` and `/usr/include/vitra_math.h`).
- **vLang:** `toolchain/vlang-vos -I user/display -I user/vitra/vlang app.vl -o app.elf -lvitra -lvosdisplay -lharfbuzz -lfreetype -lm` (module installed at `/usr/share/vlang/vitra.vl`).

## Pipeline Features

- **Vertex & Clipping (`vertex.c`, `clip.c`):** `FLOAT1–4`, `UNORM8x4`, `UINT16x2` vertex attributes, indexed/instanced draws, `TRIANGLES` & `TRIANGLE_STRIP`, 32-entry post-transform cache, near/far clipping, 64× guard-band, culling, viewport & scissor.
- **Rasterizer (`setup.c`, `bin.c`, `raster.c`):** 64×64 tiles, 8×8 block trivial-reject / trivial-accept with an edge-free row-span fast path for fully covered blocks, 2×2 quad stepping, perspective-correct varyings, and standard 4× MSAA sample positions `(-2,-6), (+6,-2), (-6,+2), (+2,+6)` (in 28.4 sixteenths).
- **Fragment Stage (`fragment.c`):** early/late depth (`D32F`, `D24S8`, all 8 compare ops), full front/back stencil test & 8 ops with read/write masks, 12 blend factors (incl. `CONSTANT`) & 5 blend ops (`ADD`, `SUBTRACT`, `REVERSE_SUBTRACT`, `MIN`, `MAX`), color write masks, and per-sample 4× MSAA depth/stencil/color writes.
- **Textures (`texture.c`, `resource.c`):** `REPEAT`, `CLAMP`, `MIRROR` addressing; `NEAREST` and `LINEAR` (bilinear) filtering; box-filter mipmap generation; quad-derivative LOD selection (`min_lod`, `max_lod`, `lod_bias`); nearest-mip and trilinear mip filtering via `vitra_sample_quad()`.
- **Async Submission & Early Bin Flush (`queue.c`):** `vitra_submit()` with a `vitra_fence` runs asynchronously on a dedicated submission thread; unfenced submits drain pending async work first so submission order is preserved. Passes exceeding 32,768 accumulated triangles between draws flush tiles mid-pass with `STORE_KEEP`/`LOAD_KEEP` to bound triangle/bin memory.

## Shader ABI

```c
typedef void (*vitra_vertex_fn)(void *user, const vitra_bindings *b,
                                const float *const *attrs,
                                uint32_t vertex_index, uint32_t instance_index,
                                float *pos, float *varyings);

typedef void (*vitra_fragment_fn)(void *user, const vitra_bindings *b,
                                  const vitra_fs_quad *q, vitra_fs_out *out);
```

The leading `user` pointer matches vLang's closure/function-value ABI (`src/vlang.c` provides trampolines for `vitra.vl`).

## Environment Variables

| Variable | Effect |
|---|---|
| `VITRA_VALIDATE=1` | Print validation warnings to `stderr` on API misuse. |
| `VITRA_STATS=1` | Print per-pass front-end and tile timings to `stderr`. |
| `VITRA_WORKERS=N` | Override worker thread count (1–64; defaults to online hart count from `sched_getaffinity`). |
| `VITRA_BACKEND=sw` | Force the software rasterizer even when `/dev/vosgpu` (VirtIO-GPU 3D / Virgl) is available. |

## Virgl GPU Backend (Phase 21 Step 4)

When QEMU runs with `virtio-gpu-gl-device` (e.g. `make run-gui GPU_3D=1` on a host with Virgl/OpenGL, such as WSLg `-display sdl,gl=on`), the kernel exposes `/dev/vosgpu` (`user/include/vos_gpu.h`, `kernel/drivers/virtio_gpu_3d.c`).

- **`vslc` TGSI backend (`user/vitra/vslc/tgsi_emit.inc`):** emits `VERT` / `FRAG` TGSI text alongside C11 shaders (registered automatically via `__attribute__((constructor))` for AOT headers or exported symbols for `--shared`). Unsupported constructs emit `NULL` and fall back to C11 transparently.
- **Vitra Virgl driver (`user/vitra/src/virgl.c`, `virgl_proto.h`):** probed automatically at `vitra_device_create()` unless `VITRA_BACKEND=sw`. Dispatches passes whose pipelines all carry TGSI IR over `VOSGPU_SUBMIT_3D` (supporting `CLEAR`, `phong.vsl`/`tunnel.vsl`, uniforms, textures, samplers, blending, depth/stencil `D32F`/`D24S8`, and 4× MSAA resolve via `VIRGL_CCMD_BLIT`), reading back color/resolve targets for CPU readers and `/dev/fb0`.
- **Textures that stay on the GPU:** `VITRA_TEXTURE_GPU_ONLY` targets are never read back after a pass (intermediate buffers such as blur levels; `vitra_texture_read` refuses them), and `VITRA_TEXTURE_SCANOUT` colour textures can be shown directly: `vitra_texture_scanout(dev, t)` puts one on the screen in place of `/dev/fb0` (`NULL`, the texture's destruction or closing the device gives the screen back) and `vitra_texture_flush(t, x, y, w, h)` sends a rectangle to the display. Both return `VITRA_ERROR_UNSUPPORTED` on the software rasterizer; `vitra_device_gpu(dev)` tells which one a device uses. The kernel side is `VOSGPU_SET_SCANOUT` / `VOSGPU_FLUSH` on `/dev/vosgpu`.
- **Partial uploads:** `vitra_texture_write` of a single-level texture, and `vitra_texture_touch(t, x, y, w, h)` for an external texture whose memory the caller changed, send only the changed rectangle (the union of the rectangles since the last pass) instead of the whole texture.
- **TGSI temporaries:** `vslc` frees the temporaries of an expression when its statement ends and those of a block's variables when the block ends, so long shaders such as the compositor's glass stay well under TGSI's 256.
- **2D compatibility:** on 2D-only QEMU (e.g. macOS Homebrew QEMU without Virgl) `/dev/vosgpu` is absent and Vitra runs entirely on the tile-based software rasterizer with zero API changes.
- **Measured `tunnel.vsl` 640×480 benchmark (WSLg, `-display sdl,gl=on`):**
  - AArch64: `virgl=16.66 ms/frame` vs `sw=115.96 ms/frame` (**6.96× speedup**).
  - RISC-V: `virgl=17.57 ms/frame` vs `sw=183.24 ms/frame` (**10.43× speedup**).

## The window server's GPU compositor (Phase 25 U7)

With `/dev/vosgpu`, `vdisplay` composites on the GPU (`user/display/gpu/`: `gpucomp.c`, `quad.vsl`, `glass.vsl`). The CPU still draws the wallpaper and the windows into the back buffer (the scene), and the translucent panels' content with the overlays (minimize and close ghosts, the window switcher, a drag icon) into a top layer; the top layer is drawn twice, over black and over white, and the difference gives each pixel's coverage, so the existing drawing code makes a premultiplied layer unchanged. Both buffers are external Vitra textures, sent by damaged rectangle. Each frame then runs on the GPU into a scanout texture: the scene; the glass plates of the menu bar, Dock, menus and lenses (`glass.vsl`: the same four `glass_level` looks as the CPU's `frost()`, with a G2 superellipse SDF, bevel refraction with red/blue dispersion, saturation, meniscus and rim) over a blur made by a downsample and four-tap Kawase passes at a quarter (frosted) or half (liquid) of the size; and the top layer. The display shows that texture directly, so nothing is copied back.

`compositor = cpu` in `desktop.conf` (System Settings > Display > GPU Compositing, or `vsettings set compositor cpu`) or `VDISPLAY_GPU=0` keeps the CPU compositor, which is also what runs without a 3D GPU and what `vdisplay` falls back to if a GPU frame fails. The `gpu-desktop` smoke group (opt-in, needs a GL-capable QEMU such as WSLg) logs in on a `virtio-gpu-gl-device`, takes the desktop as the GPU draws it, switches to `compositor = cpu`, and checks the two pictures are the same and the same way up (QEMU has no `screendump` surface for a GL display, so the test captures the QEMU window from X11).

## Tests & Examples

- **Examples:** `/usr/bin/vitra_showcase` (`.vsl` Phong sphere, stencil outline, alpha blending, 4× MSAA), `/usr/bin/vitra_tunnel` (animated `.vsl` corridor with trilinear mipmaps, distance fog, 4× MSAA), `/usr/bin/vitra_cube` (`--msaa`, `M`), `/usr/bin/vitra_cube_vl` (`--msaa`, `vitra.vl` `Vec2`/`Vec3`/`Vec4`/`Mat4` value types), `/usr/bin/vitra_obj` (Wavefront `.obj` and glTF 2.0 `.glb` viewer with Vitra glyph-atlas HUD and `--msaa`/`M`; default `/usr/share/vitra/models/knot.obj`, plus `/usr/share/vitra/models/knot.glb`).
- **Shaders (`.vsl`):** see [vsl.md](vsl.md). `/usr/bin/vslc` compiles `.vsl` files (e.g. `/usr/share/vitra/shaders/phong.vsl`, `tunnel.vsl`) into C11 matching Vitra's 2×2 quad SoA ABI (AOT `--prefix` or `--shared` for runtime `vitra_shader_compile()` via `clang -shared` + `dlopen`). Vim syntax highlighting (`vsl.vim`) and `vlangc lsp` `.vsl` support are included.
- **Quickstart:** see [quickstart.md](quickstart.md) for hands-on commands and controls.
- **Unit & reference tests:** `/usr/vos/bin/vitra_test [NAME]` (35 tests including `vsl_aot` and tolerance image comparison with PPM diff output), `/usr/vos/bin/vitra_vsl_test` (dynamic runtime `.vsl` compilation + `dlopen` test), `/usr/vos/bin/gpu3d_test` (raw Virgl `/dev/vosgpu` clear test), and `/usr/vos/bin/vitra_gpu_test` (compares Virgl vs `VITRA_BACKEND=sw` across clear, `phong.vsl`, blending, stencil, 4× MSAA, and `tunnel.vsl` benchmark; opt-in `vitra-gpu` smoke group).
