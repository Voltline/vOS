# vOS Quickstart & Hands-On Guide

A practical guide to booting **vOS**, exploring the graphical desktop, trying the **Vitra** 3D demos (with 4× MSAA), and working with **`.vsl`** shaders.

## 1. Booting vOS

On Apple Silicon, **AArch64** runs under HVF at native speed (recommended):

```bash
# Build and launch the graphical desktop (uses build/aarch64/disk.img)
make ARCH=aarch64 run-gui

# Or boot a prebuilt test image without modifying your disk.img
make ARCH=aarch64 DISK_IMG=build/aarch64/disk-gemini.img run-gui
```

For **RISC-V 64** (TCG emulation):

```bash
make run-gui
# or
make DISK_IMG=build/disk-gemini.img run-gui
```

Console-only mode:

```bash
make ARCH=aarch64 run   # or `make run` for RISC-V
```

- **Default accounts:** `vos` / `vos` (desktop user, member of `video`, `input`, `users`), `root` / `vos`.
- **Shutting down:** choose **Shut Down** from the top-left vOS menu, run `poweroff` inside a terminal, or press `Ctrl-A` then `X` to exit QEMU immediately.

## 2. Vitra 3D Demos

Open **`vterm`** from the Dock and run any of the preinstalled Vitra programs:

| Command | Highlights | Controls / Flags |
|---|---|---|
| `vitra_showcase` | **Feature showcase:** AOT `.vsl` Blinn-Phong sphere, trilinear mipmaps, `D24S8` stencil outline, orbiting alpha-blended glass panels, **4× MSAA on by default** | Left-drag orbit, scroll zoom, **`M`** MSAA, **`S`** stencil outline, **`B`** blending; `--no-msaa`, `--seconds N`, `--size WxH` |
| `vitra_tunnel` | **Animated `.vsl` shader corridor:** scrolling neon grid with trilinear mipmaps, pulse waves, distance fog, **4× MSAA on by default** | **`M`** MSAA, **`Space`** pause; `--no-msaa`, `--seconds N`, `--size WxH` |
| `vitra_cube` | C instanced lit cubes benchmark | **`M`** toggle 4× MSAA; `--msaa`, `--cubes N`, `--frames N`, `--size WxH` |
| `vitra_cube_vl` | vLang textured spinning cube (`Vec2`/`Vec3`/`Vec4`/`Mat4` value types; also in the Dock) | `--msaa`, `--seconds N` |
| `vitra_obj` | Wavefront `.obj` and glTF 2.0 `.glb` viewer with Vitra glyph-atlas HUD | Left-drag orbit, scroll zoom, **`M`** toggle 4× MSAA; `--msaa`, `--seconds N`, `--size WxH` |

Examples:

```bash
# Compare 1x vs 4x MSAA on the instanced cube benchmark with pass timings
VITRA_STATS=1 vitra_cube --cubes 5 --size 640x480
VITRA_STATS=1 vitra_cube --cubes 5 --size 640x480 --msaa

# View bundled Wavefront OBJ and glTF 2.0 GLB models
vitra_obj /usr/share/vitra/models/knot.obj
vitra_obj /usr/share/vitra/models/knot.glb --msaa

# Try the full feature showcase and animated .vsl tunnel
vitra_showcase
vitra_tunnel
```

Useful environment variables for any Vitra app:

- `VITRA_STATS=1` — print per-pass front-end/tile times, triangle counts, and early bin flushes to `stderr`.
- `VITRA_WORKERS=N` — override worker thread count (defaults to online hart count).
- `VITRA_VALIDATE=1` — report API misuse warnings to `stderr`.

## 3. Working with `.vsl` Shaders & Tests

Two example shaders are installed under `/usr/share/vitra/shaders/`: `phong.vsl` and `tunnel.vsl`.

```bash
# Open a shader in Vim (syntax highlighting via vsl.vim)
vim /usr/share/vitra/shaders/phong.vsl

# Compile AOT to C11 matching Vitra's 2x2 quad SoA ABI
vslc /usr/share/vitra/shaders/phong.vsl -o /tmp/phong.h --prefix phong

# Compile in shared-library mode (used internally by vitra_shader_compile)
vslc /usr/share/vitra/shaders/tunnel.vsl -o /tmp/tunnel.c --shared

# Run all 35 Vitra unit and reference-image tests (or pass a single test name)
VITRA_VALIDATE=1 /usr/vos/bin/vitra_test
/usr/vos/bin/vitra_test vsl_aot
/usr/vos/bin/vitra_test ref_msaa_edge

# Run the live runtime .vsl compiler test (vslc --shared + clang -shared + dlopen)
/usr/vos/bin/vitra_vsl_test
```

See [vitra.md](vitra.md) for the API guide and [vsl.md](vsl.md) for the `.vsl` language specification.

## 4. Desktop & Toolchain Highlights

- **Desktop apps:**
  - `vterm` — graphical terminal emulator (runs `fish`, `bash`, `vim`, `htop`, `tmux`).
  - `vfiles` — Finder-style file manager with smooth scrolling, context menu, and Capsicum sandboxing.
  - `vedit` — graphical text editor with menus, clipboard, smooth scrolling, and context menu.
  - `vprefs` — System Settings: wallpapers, live **Timezone**, **Users**, live **Display Scale** (with reload confirmation dialog), **Appearance** (4-tier glass material, Reduce Motion, **Dock Size**), and **Pointer & Scroll**.
  - `vmon` — Activity Monitor: live CPU/per-core charts, stacked memory & page cache bar, VirtIO-blk/VFS I/O graph, sortable process table, and `/proc/vos/*` kernel telemetry (`--tab overview|processes|kernel`, `--seconds N`).
  - `vlens` — standalone draggable Liquid Glass lens (`220×220` pt, same glass pipeline as the Dock; drag to move, right-click to switch glass tier or close, `Esc`/`q` closes).
  - `vclock` — analog clock synced to the active timezone.
  - `vview` — PPM/BMP image viewer with Capsicum fd sandboxing.
- **macOS-proportioned resizable Dock:** icons and capsule scale together (`36..76` pt, default `52` pt). Resize by dragging the Dock's top edge or separator vertically, scrolling over the Dock, or using **System Settings → Appearance → Dock Size**.
- **Liquid Glass tiers (`vprefs` or `vlens` right-click):** `Liquid` (crystal-clear interior with 82% sharp + 18% micro-blur and smooth bilinear G2 SDF edge-bevel refraction/dispersion), `Liquid Lite` (50/50 translucent), `Frosted` (standard blurred glass), and `Solid`.
- **VirtIO-GPU 3D (Virgl) on WSLg:** run with `GPU_3D=1` on a host with `qemu-system-modules-opengl` + `libvirglrenderer1` and WSLg (`-display sdl,gl=on -device virtio-gpu-gl-device`) to accelerate dual-target `.vsl` Vitra shaders (~7–10× faster than software rasterization).
- **Shells & tools:** `fish` (login shell), `bash`, `htop`, `tmux`, `vim`, `strace`, `gdb`, `vtrace`.
- **Native compiling:**
  - `clang++ -std=c++20 -O2 -include-pch /usr/include/c++/v1/vos_std.O2.hpp.pch app.cpp -o app`
  - `vlangc app.vl -o app` (native self-hosting via `/bin/llc` + `/bin/ld.lld`)
- **Audio:** `vplay --write-wav /tmp/tone.wav 440 400 && vplay /tmp/tone.wav`
- **SSH (while QEMU is running):** from the host, `ssh -p 2222 vos@127.0.0.1` (password `vos`).

## 5. Measuring desktop and memory activity

Run `vtrace record -e display -s 5 -o /tmp/display.json` as root while moving a window.
The display track marks input batches without recording key codes or pointer coordinates.
Match `fb_submit` and `fb_done` by sequence number to measure VirtIO 2D queue time.
The pixel count belongs to the submission. Completion indicates that the driver reaped the
request. It does not establish when the host displayed a frame or which input caused it.

Compare counter deltas around a workload. In `/proc/vos/mm`, `anon_scanned` counts page table
probes, including holes, and `anon_aged` counts accessed bits cleared. Both include pressure
sampling. `anon_freed` and `reclaim_ns` cover explicit anonymous reclaim, including fallback
sweeps. In `/proc/vos/fs`, `journal_bios` counts descriptor and payload writes. Compare it
with the sum of `tx_commits` and `tx_blocks` for successful transactions. Commit records,
flushes and checkpoints are separate.

### Reclaim after a swap-in

Run `swap_test refault` in vsh to restore 128 pages, request another 256 evictions and
read the original 128 pages again. The `reread` value is the change in the system-wide
decompression counter during that last read. Other processes can affect the result.

In `/proc/vos/mm`, `anon_refaults` counts successful demand restores from compressed
memory or disk. `anon_skipped` counts probes that found a recently restored page,
including repeated visits. `anon_fallbacks` counts reclaim requests that needed a
full sweep. Each address space tracks 16 regions of 64 pages for up to 250 ms.
Short probes can inspect up to 512 extra entries to find alternatives. Full sweeps
and explicit disk reclaim ignore protection.

`echo refault_window_ms 1000 > /proc/vos/mm` changes how long a restored region stays
protected (0 turns protection off, 10000 ms at most); `/proc/vos/mm` shows the current
value. `swap_test mixed SECONDS [WINDOW_MS [FILE_PERCENT [BATCH_PERCENT]]]` runs a hot
working set of a quarter of RAM beside a batch job and a file reader, with a swap file of
half of RAM, and prints the hot set's round times and the swap-in counters for comparing
windows. Measurements behind the 250 ms default are in Phase 29's item 6 results.

### Experimental object placement

With a matching vLang compiler and runtime, build a program with
`toolchain/vlang-vos --lifetime-placement app.vl -o app`. The native compiler
accepts the same option. Compare against a build without the flag before enabling
it for a workload. The hint can increase slack when object lifetimes are similar.
`VmHWM` in `/proc/PID/status` is a process's peak resident memory, for such comparisons.
