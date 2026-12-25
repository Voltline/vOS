# Vitra Shader Language (`.vsl`) Specification

**Vitra Shader Language (`.vsl`)** is the vLang-style shader dialect for **Vitra** (Phase 21 Step 2). Shaders are compiled by **`vslc`** into vectorized-friendly, self-contained C11 code matching Vitra's 2×2 quad SoA shader ABI (`vitra_vertex_fn` and `vitra_fragment_fn`):

- **AOT (ahead of time):** `vslc shader.vsl -o shader.h --prefix my_shader` generates `<prefix>_vs`, `<prefix>_fs`, `<prefix>_nvaryings`, and `<prefix>_flags`, compiled directly with `-O2 -msimd`.
- **Runtime:** `vitra_shader_compile(dev, source, &shader)` invokes `/usr/bin/vslc --shared` and `/usr/bin/clang -shared -fPIC`, then loads the module via `dlopen()` inside dynamically linked executables.

## 1. Types

| Type | Meaning |
|---|---|
| `f32`, `i32`, `u32`, `bool`, `void` | Scalar types |
| `vec2`, `vec3`, `vec4` | 2-, 3-, 4-component `f32` vectors |
| `mat4` | Column-major 4×4 `f32` matrix (`v' = M * v`) |
| `sampler2D` | Combined texture/sampler slot reference |

## 2. Top-Level Declarations

```vsl
uniform Scene : 0 {
    view_proj: mat4;
    model: mat4;
    light_dir: vec3;
    ambient: f32;
}

texture albedo : 0;

in 0 a_pos: vec3;
in 1 a_normal: vec3;
in 2 a_uv: vec2;

varying 0 v_normal: vec3;
varying 1 v_uv: vec2;
```

- `uniform <Name> : <slot> { <field>: <type>; ... }` — binds uniform buffer slot `0..3`. Field offsets follow standard C struct layout matching the host uniform struct.
- `texture <name> : <slot>;` — binds texture + sampler slot `0..7`.
- `in <loc> <name>: <type>;` — vertex attribute slot `0..7` (available in `@vertex`).
- `varying <loc> <name>: <type>;` — interpolated vertex-to-fragment value. `vslc` assigns contiguous float slots inside `varyings[0..15]` ordered by `loc`.

## 3. Entry Points & Helper Functions

```vsl
func diffuse(n: vec3, l: vec3) -> f32 {
    return max(0.0, dot(n, l));
}

@vertex
func vs_main() -> vec4 {
    let world: vec4 = Scene.model * vec4(a_pos, 1.0);
    v_normal = normalize((Scene.model * vec4(a_normal, 0.0)).xyz);
    v_uv = a_uv;
    return Scene.view_proj * world;
}

@fragment
func fs_main() -> vec4 {
    let texel: vec4 = sample(albedo, v_uv);
    let d: f32 = diffuse(normalize(v_normal), normalize(Scene.light_dir));
    let lit: vec3 = texel.rgb * (Scene.ambient + (1.0 - Scene.ambient) * d);
    return vec4(lit, texel.a);
}
```

- `@vertex` function takes no parameters and returns clip-space `vec4`.
- `@fragment` function takes no parameters and returns RGBA `vec4` (0..1, clamped on store).
- Inside `@vertex`: `vertex_index: u32`, `instance_index: u32` are built in.
- Inside `@fragment`: `frag_coord: vec3` (pixel centre x, y, depth), `front_facing: bool` are built in, and `discard;` drops the current pixel lane (automatically sets `VITRA_PIPELINE_DISCARDS` in `<prefix>_flags`).

## 4. Expressions & Built-in Functions

- **Literals:** integer (`42`), floating-point including scientific notation (`1.0`, `1e-3`, `2.5E2`), boolean (`true`, `false`).
- **Operators:** unary `-`, `!`; binary `+`, `-`, `*`, `/` (scalar/scalar, vec/vec, vec/scalar, scalar/vec, `mat4 * vec4`, `mat4 * mat4`), `<`, `<=`, `>`, `>=`, `==`, `!=`, `&&`, `||`, ternary `cond ? a : b`.
- **Swizzles:** `.x/.y/.z/.w` or `.r/.g/.b/.a`, length 1..4 (e.g., `v.xyz`, `c.rgb`, `v.xx`, `p.w`).
- **Constructors:** `vec2(...)`, `vec3(...)`, `vec4(...)` (accepting combinations of scalars and smaller vectors summing to 2, 3, or 4 components), `f32(x)`, `i32(x)`, `u32(x)`.
- **Statements:** `let name [: type] = expr;`, assignment (`=`, `+=`, `-=`, `*=`, `/=`), `if`/`else`, `while`, `for (let i = 0; i < N; i += 1)`, `break;`, `continue;`, `return expr;`, `discard;`.
- **Built-ins:** `dot(a, b)`, `cross(a, b)`, `normalize(v)`, `length(v)`, `clamp(x, lo, hi)`, `mix(a, b, t)`, `max(a, b)`, `min(a, b)`, `pow(x, y)`, `sqrt(x)`, `abs(x)`, `sin(x)`, `cos(x)`, `floor(x)`, `fract(x)`, `reflect(i, n)`, `smoothstep(e0, e1, x)`, `sample(tex, uv)`.

### Quad Derivative Sampling (`sample`)

In `@fragment`, `sample(tex, uv)` evaluates `uv` across all 4 lanes of the 2×2 pixel quad and invokes `vitra_sample_quad()` once per quad, preserving accurate screen-space derivative LOD selection and trilinear mip filtering. For best results, avoid placing `sample(...)` inside divergent per-pixel `if` branches.

## 5. CLI & Runtime API

```bash
# AOT: emit a header/C file defining <prefix>_vs, <prefix>_fs, <prefix>_nvaryings, <prefix>_flags
vslc user/vitra/examples/phong.vsl -o build/vitra/phong_vsl.h --prefix phong_vsl

# Shared-object mode (used by vitra_shader_compile)
vslc shader.vsl -o /tmp/shader.c --shared
```

```c
vitra_shader *sh = NULL;
if (vitra_shader_compile(dev, vsl_src, &sh) == VITRA_OK) {
    vitra_pipeline_desc pd = {
        .struct_size = sizeof(pd),
        .vertex_fn = vitra_shader_vertex(sh),
        .fragment_fn = vitra_shader_fragment(sh),
        .nvaryings = vitra_shader_nvaryings(sh),
        .flags = vitra_shader_flags(sh),
        /* ... */
    };
    /* create pipeline, render, then destroy shader after pipeline */
}
```

Environment overrides for `vitra_shader_compile()`: `VSL_VSLC` (default `/usr/bin/vslc`) and `VSL_CC` (default `/usr/bin/clang`).
