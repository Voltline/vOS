# vOS Desktop UX, Motion, Vitra GPU & Liquid Glass Plan

This document records the forward design and phased implementation plan for two connected initiatives:

1. **Phase 21 Step 4 — Vitra GPU Driver (VirtIO-GPU 3D / Virgl):** hardware-accelerated 3D rendering inside QEMU with seamless software fallback.
2. **Phase 25 — Desktop Motion, Interaction, Vitra-Backed Compositor & Liquid Glass (Visor-Ready):** system-level non-linear animations, macOS-inspired choreography, drag-and-drop (with Capsicum fd handoff), context menus, scroll/trackpad handling, and a multi-tier Liquid Glass material system shared with the future **Visor** UI framework.

> **Work Split Note:** The earlier coarse-grained split in `work-split.md` will be re-balanced before Phase 25 implementation begins.

---

## Part 1 — Phase 21 Step 4: Vitra GPU Driver (VirtIO-GPU 3D / Virgl)

### 1.1 Host QEMU Environment (Verified 2026-12-26)

| Host | Status | Notes |
|---|---|---|
| **WSL (Ubuntu 24.04, QEMU 8.2.2)** | Ready | Installed `qemu-system-modules-opengl`, `libvirglrenderer1`, and `qemu-system-gui`. WSL2 has no `/dev/dri/renderD128`, so `-display egl-headless` fails (`no drm render node available`). Use **WSLg + `/dev/dxg`** with `DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/mnt/wslg/runtime-dir` and `-display sdl,gl=on -device virtio-gpu-gl-device`. Note that QEMU 8.2 only registers `virtio-gpu-gl-device` when a `gl=on` display backend is enabled. |
| **macOS (Homebrew QEMU 11.2.0)** | 2D only | Built with `cocoa`/`dbus` and 2D `virtio-gpu-device`/`virtio-gpu-pci`; lacks `virglrenderer`/ANGLE. Optional follow-up: build an isolated Virgl-capable QEMU (`libepoxy` + `virglrenderer` + ANGLE/Metal) selectable via `QEMU_AARCH64`/`QEMU_RISCV64` without replacing Homebrew QEMU. |

**Observed Boot Issue to Investigate First (Stage 1):**
When booting the existing AArch64 kernel under `-display sdl,gl=on -device virtio-gpu-gl-device`, VirtIO-GPU initializes in 2D mode (`[INIT] VirtIO-GPU ready: 1280x800 framebuffer on /dev/fb0`), then hits a kernel data abort after `VFS ready`:

```text
PANIC: kernel/arch/aarch64/entry.c:223: kernel fault esr=96000050 far=188006108 elr=40201470 spsr=800003c5 (cpu=0)
```

Investigate and fix this fault (likely MMIO slot/feature/queue handling differences on `virtio-gpu-gl-device`) as the first step of Stage 1.

**Protocol Choice:** Implement **VirtIO-GPU 3D (Virgl / Gallium TGSI)** first over existing `virtio_mmio.c` (no VirtIO-PCI rewrite required). **Venus** (Vulkan pass-through) is deferred to a later phase.

### 1.2 Staged Plan

| Stage | Scope | Acceptance |
|---|---|---|
| **G0** | `Makefile` / `tests/smoke.py` `GPU_3D=1` switch (`-device virtio-gpu-gl-device`, `-display sdl,gl=on` on WSLg; optional macOS isolated QEMU script). | Existing 2D mode remains default; `GPU_3D=1` boots cleanly after fixing the Stage 1 fault. |
| **G1** | Kernel VirtIO-GPU 3D driver (`kernel/drivers/virtio_gpu_3d.c`, minimal hook in `virtio_gpu.c`) + `/dev/vosgpu` (`user/include/vos_gpu.h`). Negotiate `VIRTIO_GPU_F_VIRGL (1 << 0)`, wire control-queue IRQ + fence wakeups, support `GET_CAPSET_INFO`/`GET_CAPSET`, `CTX_*`, `RESOURCE_CREATE_3D`, `TRANSFER_{TO,FROM}_HOST_3D`, `SUBMIT_3D`. Per-`open()` `ctx_id` cleaned up automatically on `close()`. Capsicum-safe fd-based `ioctl` + `mmap`. | `gpu3d_test` creates a 3D color resource, submits a Virgl `CLEAR`, reads back via `TRANSFER_FROM_HOST_3D`, and verifies exact color. Fallback to `-ENODEV` on 2D-only QEMU. |
| **G2** | `vslc --target=tgsi` backend compiling `.vsl` vertex/fragment shaders to Virgl TGSI text IR (`IN`/`OUT`/`CONST`/`SAMP`/`TEMP`, vector/matrix math, `dot`/`normalize`/`mix`/`clamp`/`tex`). Pipelines carrying both CPU callbacks and TGSI auto-select Virgl; CPU-only shaders transparently fall back to the software rasterizer. | Zero regressions on existing C/vLang CPU-shader apps; Phong/textured `.vsl` shaders compile cleanly to TGSI. |
| **G3** | Vitra Virgl backend (`user/vitra/src/virgl_device.c`, `virgl_cmd.c`) behind the unchanged `vitra.h` API. Auto-probe `/dev/vosgpu` with `VITRA_BACKEND=virgl\|sw` override. Map buffers, textures, mips, 4x MSAA, blend/DSA/rasterizer/vertex-element/sampler states, and command lists to `SUBMIT_3D`. | `vitra_cube`, `vitra_obj`, `vitra_showcase`, and `vitra_tunnel` run on dual-target `.vsl` (Virgl with software fallback). |
| **G4** | Present path: **4a** (initial) read back via `TRANSFER_FROM_HOST_3D` + `WAIT_FENCE` into `vd_pixels()` (zero display-protocol changes, preserves QMP `screendump`). **4b** (optional) direct 3D resource scanout / Virgl-backed `vdisplay` compositor (eliminates readback and unlocks GPU Liquid Glass). | Smooth windowed rendering under `vdisplay`. |
| **G5** | Opt-in `vitra-gpu` smoke group covering clear, triangle, depth, blend, stencil, textures/mips, 4x MSAA, `.vsl` pipelines, tolerance image comparison, and benchmarks (software vs Virgl) recorded in `docs/vitra.md` and `docs/architecture-and-roadmap.md`. | `vitra-gpu` passes; existing `vitra` and `gui` groups stay green on 2D QEMU. |

---

## Part 2 — Phase 25: Desktop Motion, Interaction, Vitra Compositor & Liquid Glass

The goal is a cohesive, responsive, macOS-inspired desktop where **all system libraries are designed first-class for the future Visor UI framework**, so apps written in Visor inherit animations, drag-and-drop, context menus, and Liquid Glass materials by default.

### 2.1 System-Level Non-Linear Animation Engine (`anim.vl` + `vos_anim.h`)

A pure math/clock module independent of the window server, designed to match Visor's declarative animation semantics:

- **Analytical damped spring (`Spring`):**
  - Supports both physics parameters (`stiffness`, `damping`, `mass`) and SwiftUI-style (`response`, `damping_fraction`).
  - Covers overdamped, critically damped (`zeta = 1`), and underdamped bounce (`zeta < 1`) analytically.
  - **Interruptible & velocity-continuous (retargetable):** changing a target mid-flight preserves instantaneous velocity so rapid Dock hovers, interrupted window zooms, or cancelled drags never snap or pop.
- **Non-linear timing curves (`TimingCurve`):**
  - `CubicBezier(x1, y1, x2, y2)` solved via Newton-Raphson with bisection fallback.
  - Built-in macOS-style presets: `easeOut`, `easeInOut`, `decelerate(0.22, 1.0, 0.36, 1.0)`, `quickExit(0.4, 0.0, 1.0, 1.0)`.
- **Typed animated values & linear-light color:**
  - `AnimFloat`, `AnimVec2`, `AnimRect`, and `AnimColor` (interpolated in linear-light space to avoid muddy midtones).
- **Demand-driven 60 fps clock (`AnimClock` / `AnimGroup`):**
  - Driven by `CLOCK_MONOTONIC` and `vdisplay` `FRAME` callbacks.
  - Once every active value settles within rest thresholds (`|x - target| < eps && |v| < eps_v`), it stops requesting `FRAME` callbacks (**0% idle CPU**).
- **Accessibility switch:** respects `reduce_motion` in `desktop.conf` (snaps or short-fades transitions when enabled).

### 2.2 Action-Wide Animation Choreography (macOS-Inspired)

Once `anim.vl` lands, wrap every primary interaction in an appropriate non-linear animation:

#### Compositor-Level (`vdisplay.vl` — automatic for all apps)
| Action | Animation |
|---|---|
| Window open | Scale `0.92 -> 1.0` + opacity `0 -> 1` (critically damped spring, ~220 ms) with shadow fade-in |
| Window close | Scale `1.0 -> 0.94` + opacity `1 -> 0` (quick decelerate, ~140 ms) using a final-frame snapshot |
| Minimize / restore | Smooth affine scale + translation toward/from the owning Dock icon anchor (upgradeable to true Genie mesh warp once the Vitra compositor lands) |
| Zoom (green button / double-click title bar) | Spring interpolation of window bounds |
| Focus switch / `Alt+Tab` | Smooth title bar luminance and shadow depth transition (150 ms); spring-animated `Alt+Tab` switcher bar and sliding highlight capsule |
| Dropdown & context menus | Scale `0.96 -> 1.0` from anchor + fade-in (150 ms); fast fade-out (100 ms) |
| Wallpaper switch (`RELOAD_SETTINGS`) | 350 ms crossfade between previous and new wallpaper |
| Login / lock / user switch | Gentle background zoom + fade; desktop emerges from `0.97 -> 1.0` |
| Drag preview layer | Spring pick-up scale, gentle hover pulse over valid drop targets, settle fade on drop, spring-back to origin on reject |

#### Shell & First-Party App Level
- **Dock (`vshell.vl`):**
  - **Magnification wave:** Gaussian/cosine falloff over 3–5 neighboring icons (`1.0x -> 1.55x`), with each icon's scale, Y-lift, and the enclosing Dock capsule width driven by independent retargetable `Spring`s.
  - **Launch bounce:** damped gravitational bounce when starting an unopened app, settling cleanly once its `TOPLEVEL` appears; running indicator dot pops in via spring.
  - **Reorder / add / remove:** neighboring icons slide aside via springs.
- **Menu bar (`vshell.vl`):** sliding hover highlight capsule and animated dropdown reveal.
- **`vfiles`:** inertial smooth scrolling with overscroll bounce, sliding sidebar selection pill, animated directory transitions, hover highlight on drop-target folders.
- **`vedit`:** smooth scrolling, breathing cursor fade, translucent drop-target overlay fade when dragging files over the window.
- **`vterm`:** smooth scrollback, context menu, and visual feedback when dropping escaped paths.
- **`vprefs`:** sliding sidebar selector, pane transition fade + micro-offset, wallpaper card hover lift & spring selection ring, spring toggle switches.

### 2.3 System-Level Drag & Drop (Capsicum-Compatible)

Extend `proto.vl`, `vdisplay.vl`, `display.vl`, and `libvosdisplay` with a lightweight `wl_data_device`-style drag-and-drop protocol:

- **MIME types & secure fd handoff:**
  - `text/uri-list` (file paths), `text/plain;charset=utf-8` (text selections), `application/x-vos-dock-item` (Dock reorder/removal).
  - Supports attaching scoped `SCM_RIGHTS` file descriptors on `DRAG_DROP` (matching the existing clipboard memfd model), so sandboxed Capsicum targets (`vview --fd`, sandboxed `vedit`) can safely open dropped files directly.
- **Protocol messages:**
  - Requests: `START_DRAG(src_win, serial, mimes, icon_buf, hot_x, hot_y, actions)`, `DRAG_ACCEPT(serial, mime, action)`, `DRAG_SET_DATA(mime, memfd)`, `DRAG_FINISH(accepted)`.
  - Events (target): `DRAG_ENTER`, `DRAG_MOTION`, `DRAG_LEAVE`, `DRAG_DROP(x, y, action, mime, memfd[, file_fd])`.
  - Events (source): `DRAG_ENDED(accepted, action)`.
- **UX details:** 4–6 px drag hysteresis threshold; semi-transparent `ARGB8888` compositor drag icon with soft shadow, multi-item badge, and `+` badge on Copy (`Alt/Option`); spring-back animation on rejected drop.
- **Initial cross-app flows:**
  - `vfiles` -> `vedit` (open text/code file)
  - `vfiles` -> `vview` (open `.ppm`/`.bmp` image)
  - `vfiles` -> `vterm` (insert shell-escaped path)
  - `vfiles` <-> `vfiles` (move/copy into folder or sidebar favorite)
  - `vedit` <-> `vedit` / `vterm` (drag selected text)
  - `vshell` Dock (reorder icons, drag off to remove, drop files onto app icons to open)

### 2.4 System-Level Context Menus

Build on existing `ROLE_MENU = 4`, `BTN_RIGHT = 0x111`, and `close_menus()`:

- **Protocol addition:** `SET_ANCHOR(parent_win, rel_x, rel_y)` for `ROLE_MENU` so `vdisplay` converts window-relative coordinates to screen space, clamps/flips automatically against screen edges, and avoids the menu bar and Dock.
- **Shared component (`user/display/menu.vl` + C helper):** unified rounded glass style, separators, disabled items, right-aligned shortcut hints, nested submenus, arrow/Enter/`Esc` keyboard navigation, and animated open/close.
- **Coverage:**
  - Desktop background (New Folder, Change Wallpaper, Open Terminal, Display Settings)
  - Dock icons (New Window, Show/Restore, Keep/Remove from Dock, Quit)
  - `vfiles` (item: Open, Open With `vedit`/`vview`, Copy Path, Rename, Copy, Delete; background: New File/Folder, View Mode, Hidden Files, Open Terminal Here)
  - `vedit` (Cut, Copy, Paste, Select All, Save)
  - `vterm` (Copy, Paste, Clear, Reset)
  - `vview` (Actual Size, Fit Window, Set as Wallpaper)

### 2.5 Scroll Direction, Trackpad Detection & Inertial Scrolling

- **Current QEMU limitation:** host Cocoa/SDL maps both trackpad two-finger scroll and mouse wheel ticks into generic `EV_REL / REL_WHEEL` integer events without source tags, so QEMU cannot reliably distinguish physical trackpads from mice automatically.
- **Two-layer solution:**
  1. **Hardware auto-classification (for real hardware / multitouch input):** when enumerating `/dev/input/event*` in `vdisplay.vl`, inspect `EVIOCGNAME`, `EVIOCGPROP` (`INPUT_PROP_POINTER`), and `EVIOCGBIT(EV_REL)` (`REL_WHEEL_HI_RES = 11`, `REL_HWHEEL_HI_RES = 12`). Classify devices as `trackpad` or `mouse` independently and forward high-resolution deltas when available.
  2. **Settings override (works immediately in QEMU):** add `scroll_natural` (plus per-class `scroll_natural_mouse` and `scroll_natural_trackpad`) to `desktop.conf` and a **Pointer & Scroll** pane in `vprefs`, applied live via `RELOAD_SETTINGS`.
  3. **Inertial smooth scrolling:** drive scroll offsets in `vfiles`, `vedit`, `vterm`, and `vprefs` through `anim.vl` with gentle overscroll bounce.

### 2.6 Vitra-Backed Compositor & Multi-Tier Liquid Glass Material System

To move beyond flat CPU translucency and prepare the visual foundation for **Visor**:

- **Vitra compositor backend:** optionally render `vdisplay`'s desktop scene (wallpaper, shadowed rounded windows, animated transforms, glass surfaces, overlays) through **Vitra** — targeting Virgl GPU when `/dev/vosgpu` is available and gracefully falling back to software Vitra / existing CPU compositor when not.
- **Multi-tier material quality (`glass_level` in `desktop.conf` + `vprefs`):**
  Every surface using the system material component scales smoothly across four tiers so users can trade fidelity for performance (or accessibility):

| Tier | Config Value | Visual Effect | Target Backend |
|---|---|---|---|
| **0** | `solid` | Opaque / simple alpha fill, crisp hairline border (also used by `reduce_transparency`) | CPU / any |
| **1** | `frosted` | **Minimum glass tier:** downsampled backdrop blur (separable Gaussian or dual-Kawase pyramid) + subtle neutral tint + hairline border | CPU / Vitra SW / Virgl |
| **2** | `liquid_lite` | Frosted backdrop blur + G2 squircle SDF specular rim highlight + adaptive background luminance tint (light/dark text contrast) | Vitra SW / Virgl |
| **3** | `liquid` | **Full macOS Liquid Glass:** multi-pass dual-Kawase backdrop blur (`.vsl`), SDF edge-normal refraction/displacement, Fresnel rim specular highlight, subtle chromatic dispersion, and pointer-reactive sheen | Virgl GPU (recommended) |

- **Visor default styling:** package the material system (`material.vl` / `.vsl` glass shaders), animation engine (`anim.vl`), and core widgets (`menu.vl`, buttons, pills, sidebars, toggles, popovers) as part of the native UI library so applications written with **Visor** automatically render with the user's configured Liquid Glass tier by default.
- **Implementation reference:** standard open-source implementations of Dual-Kawase blur pyramids and 2D SDF glass refraction shaders will be consulted when writing the `.vsl` shaders and CPU frosted fallback.

### 2.7 Suggested Phase 25 Execution Order

| Step | Work | Key Outcome |
|---|---|---|
| **U1** | `anim.vl` + `vos_anim.h` + unit tests (**Done — Milestone A**) | Analytical springs, retargeting, cubic Bezier, linear-light color, demand-driven clock |
| **U2** | Scroll direction detection + `desktop.conf` / `vprefs` Pointer & Scroll + smooth scrolling (**Done — Milestone A**) | Instant natural/traditional toggle + inertial scroll in `vfiles`/`vedit` |
| **U3** | Context menu `SET_ANCHOR` + `menu.vl` + app menus (**Milestone A: `vfiles`/`vedit` wired; `vterm`/`vview` next**) | Clamped right-click menus with opaque accent highlight |
| **U4** | Compositor-level animations in `vdisplay.vl` (**Milestone A: open fade-in + wallpaper crossfade; close/minimize ghost next**) | Demand-driven 60 Hz timer; 0% idle CPU |
| **U5** | Dock wave lift, floating glass tooltip, launch bounce (**Done — Milestone A; icon bitmap scaling optional**) | Signature macOS Dock feel with compatible transparent headroom |
| **U6** | System-level Drag & Drop protocol + cross-app flows (with Capsicum fd handoff) | `vfiles` -> `vedit`/`vview`/`vterm`/folders/Dock, text drag, spring-back on reject |
| **U7** | 4-tier Liquid Glass (`solid` -> `frosted` -> `liquid_lite` -> `liquid`) + `glass_level` setting (**Done: CPU compositor in Milestone A; GPU compositor on Vitra/Virgl with `glass.vsl` and a Kawase blur, `compositor` setting, `gpu-desktop` smoke group**) | Live-switchable Liquid Glass (SDF edge refraction, chromatic dispersion, Fresnel rim, pointer sheen) |
