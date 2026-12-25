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
- **vLang:** `toolchain/vlang-vos -I user/display -I user/vitra/vlang app.vl -o app.elf -lvitra -lvosdisplay -lfreetype -lm` (module installed at `/usr/share/vlang/vitra.vl`).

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

## Tests & Examples

- **Examples:** `/usr/bin/vitra_showcase` (`.vsl` Phong sphere, stencil outline, alpha blending, 4× MSAA), `/usr/bin/vitra_tunnel` (animated `.vsl` corridor with trilinear mipmaps, distance fog, 4× MSAA), `/usr/bin/vitra_cube` (`--msaa`, `M`), `/usr/bin/vitra_cube_vl` (`--msaa`, `vitra.vl` `Vec2`/`Vec3`/`Vec4`/`Mat4` value types), `/usr/bin/vitra_obj` (Wavefront `.obj` and glTF 2.0 `.glb` viewer with Vitra glyph-atlas HUD and `--msaa`/`M`; default `/usr/share/vitra/models/knot.obj`, plus `/usr/share/vitra/models/knot.glb`).
- **Shaders (`.vsl`):** see [vsl.md](vsl.md). `/usr/bin/vslc` compiles `.vsl` files (e.g. `/usr/share/vitra/shaders/phong.vsl`, `tunnel.vsl`) into C11 matching Vitra's 2×2 quad SoA ABI (AOT `--prefix` or `--shared` for runtime `vitra_shader_compile()` via `clang -shared` + `dlopen`). Vim syntax highlighting (`vsl.vim`) and `vlangc lsp` `.vsl` support are included.
- **Quickstart:** see [quickstart.md](quickstart.md) for hands-on commands and controls.
- **Unit & reference tests:** `/usr/vos/bin/vitra_test [NAME]` (35 tests including `vsl_aot` and tolerance image comparison with PPM diff output) and `/usr/vos/bin/vitra_vsl_test` (dynamic runtime `.vsl` compilation + `dlopen` test).
