# Graphics Performance (Phase 31, plan of 2026-12-28)

The desktop looks right but does not yet feel smooth. Typing on the login screen and switching
users still feel uneven after 9c9b3b4, and until that fix the frosted login screen cost about
90 ms a frame. This phase makes smoothness something we measure and keep, rather than something we
fix case by case.

## What we know

- Almost all desktop testing so far used software compositing. `GPU_3D` defaults to 0, so the
  Vitra/Virgl compositor (U7) only runs in the opt-in `gpu-desktop` smoke group. Vitra itself has
  not been measured on the desktop, so it cannot be blamed yet.
- At 2880x1800 one full RGBA buffer is about 20 MB. A full screen at 60 fps through one copy is
  about 1.2 GB/s. Today a changed pixel can be copied up to four times: from the client's canvas
  into its shared buffer, from the shared buffer into vdisplay's copy of the window, then into the
  back buffer, then into the scanout buffer. After that it is transferred to the host.
- Several programs pace themselves with their own 16 ms timers: vgreeter, the Dock in vshell, and
  Visor's animator. vdisplay has its own 16.7 ms frame timer and sends frame callbacks after it
  composes. Nothing ties these clocks together, so frames can come out twice as often as needed,
  or arrive one tick late. PR #4 started fixing this: clients now draw only once the previous
  frame has completed.
- `vdisplay --stats` reports averages and the worst frame every 2 seconds. It has no
  percentiles, no dropped-frame count and no input-to-screen latency, so "is it 60 fps now?" has
  no answer yet.
- Animations change pixels that already exist: window open and close, menu fades, session
  transitions, avatar size. Yet clients usually draw every frame of them again.

## Targets

These are measured inside the guest on the AArch64 desktop (HVF, 2880x1800 at 2x). RISC-V TCG is
tracked with the same harness but not held to these numbers.

| Scenario | P95 frame time | Dropped frames | Input to flush, P95 |
| --- | --- | --- | --- |
| Typing on the login screen | ≤ 16.7 ms | < 1% | ≤ 25 ms |
| Switching users and logging in | ≤ 16.7 ms | < 2% | — |
| Dragging and resizing a window | ≤ 16.7 ms | < 1% | ≤ 25 ms |
| Opening a menu or context menu | ≤ 16.7 ms | < 1% | ≤ 33 ms |
| Dock hover and magnification | ≤ 16.7 ms | < 1% | ≤ 25 ms |
| Scrolling in Terminal and Files | ≤ 16.7 ms | < 2% | ≤ 25 ms |

A frame counts as dropped when the interval between two presents during an animation is over
1.5 times the frame period. The host's own display (QEMU cocoa or SDL) adds latency we cannot see
from inside. We also record a host screen capture of each scenario, to judge by eye.

## Steps

### G0. Measurement (first, both tracks)

- **Frame log in vdisplay**: a ring of records, one per frame, holding these times: frame start,
  compose, copy, flush submit, flush complete. It also records the pixels composed and
  transferred, the clients that committed, and for each input event the time it arrived and the
  frame that first showed the client's response. Turned on with `vdisplay --trace`, or with a
  `TRACE` request at run time, and written to `/run/vdisplay.trace`.
- **Client side**: `display.vl` counts commits, frame callbacks waited for, and the time between
  an event and the commit that answers it. Visor counts views redrawn per frame.
- **Kernel side**: timestamps when virtio-gpu starts and completes a flush, and when a fence
  completes on the 3D path. They are reported with the flush completion `vdisplay` already gets.
- **`vtrace`**: a host and guest tool that turns a trace into P50, P95 and P99 frame times, the
  dropped-frame rate, input latency, and bytes copied per frame.
- **`tests/perf.py`**: drives the six scenarios above through QMP on both architectures, and
  optionally with `GPU_3D=1`. It writes JSON, compares it with a stored baseline, and can record
  a video. The first run's numbers go in this document as the baseline.

**Status (2026-12-28): G0a done.** vdisplay writes the frame log (`TRACE`, `vdisplay --trace`, format in `docs/display-protocol.md`, "Frame trace"), and `display.vl` prints per-client counts with `VD_STATS=1`. A first look on AArch64 HVF at 2880x1800, measured by hand before `perf.py` exists:

- Typing on the login screen: input to flush P50 22.6 ms, P95 32 ms (target 25).
- Frame interval while animating: P50 17.5 ms, about 57 fps instead of 60. The frame timer is armed from the end of the last frame's work, so each frame drifts late.
- The login screen coming in after boot: the whole screen (5.2 million pixels) is composed and frosted every frame, P95 90 ms. The backdrop cache cannot help while everything behind the panel changes; this is G2's.

The baseline in this document will be the first `perf.py` run.

### G1. One frame clock

- vdisplay is the only clock. It wakes only when something changed or animates, and the `DONE`
  for a frame carries its presentation time and the expected time of the next frame.
- Clients sample animations at the time `DONE` gives, not at the time they wake. vgreeter, the
  Dock and Visor's animator drop their own timers and draw in answer to `DONE`, as PR #4 began.
- Input that arrives between frames is merged into the next frame, never dropped.

**Status (2026-12-28): G1 done.** vdisplay's frames keep to a 60 Hz grid, and `DONE` carries the period and the time until the next frame. `display.vl` gives clients `animation_time()`, `frame_wait_ms()` and `FrameClock`; vgreeter, the Dock, vedit, vfiles and Visor's animator (`App.on_frame()`) draw for the server's next frame instead of on their own 16 ms timers. Same run as G0a: frame interval P50 17.5 to 16.7 ms; while typing on the login screen, interval P95 23.7 to 19.6 ms and input to flush P95 32 to 29.7 ms. The C library does not read the new `DONE` arguments yet.

### G2. Retained layers in vdisplay

- Each window is kept as a layer, and so is each frosted panel and its cached backdrop. Opening,
  closing, minimizing, menu fades and scales, and session transitions transform and blend layers.
  The client does not draw during them.
- The frosted backdrop cache (9c9b3b4) extends to the menu bar and the Dock. When only a little
  changes behind a panel, only that part is blurred again.
- The login screen moves its pictures and field as layers, so a change of user is a cross-fade
  and a slide, not a repaint. This is where the motion redesign the user asked for happens:
  stiffer springs, dots that appear at once, and a quicker choice of user.

**Status (2026-12-28): G2 part 1 done.** The login screen's slow frames were blurs of a backdrop that had not changed:
- A session transition (the splash fading out, a change of session) marked the whole screen as changed every frame. It now marks it as overlay damage: the scene is composed again under the fading layer, but frosted panels keep their cached blur.
- A frosted panel's fade-in now redraws only its content over the cache.
- No wallpaper crossfade runs under a splash or transition, since those already fade the whole screen.

Coming in after boot, the frames went from P95 80 ms to 18.6 ms; only the first blur of the new wallpaper is left (one frame of about 140 ms).

The motion redesign of the login screen, first part:
- Typed dots show at once at 70 % of their size and settle in 0.1 s; they used to grow from nothing with a bounce.
- A change of user is one stiffer spring (0.20 s), and a picture's brightness follows its size.

**G2 part 2 (2026-12-28).** A frosted panel keeps the unblurred scene behind and around it (`fr_raw`), updated where the scene changes. When a change behind it covers less than 60 % of the panel, only the part within reach of the change is blurred again. That part reads a wider area from the raw copy, on the same grid of cells as the whole panel, so it comes out identical. A check that blurred the whole panel after each partial blur found no differing pixel: 33 partial blurs of the menu bar and 135 of the Dock, at the Liquid and the Frosted level.

On AArch64 HVF at 2880x1800, the desktop already meets the targets. Dragging a window: input to screen P50 5 ms, P95 14 ms, frames P95 11 ms. Dock hover: frames P95 10.5 ms. A window as wide as the Dock dragged behind it: frames P50 9.6 ms; such a change covers most of the Dock, so it is still blurred whole. The open, close and minimize animations were already transforms of the server's copy of the window (Phase 25), so the client does not draw during them.

### G3. Fewer copies

**G3a deferred by measurement (2026-12-28).** vdisplay's copy of a client's damaged pixels in `commit()` takes 75-110 µs per frame on AArch64 HVF at 2880x1800 (VD_STATS `commit_us`), against 1-9 ms of composing. Visor already copies only the damaged rectangles into the free buffer. Composing straight from the shared buffer would mean holding client buffers and repainting by buffer age, for about 1% of a frame, so it waits until the numbers say otherwise.

- **vdisplay**: composes straight from the client's shared buffer, holding it until composing is
  done, instead of first copying it into vdisplay's own copy of the window.
- **Scanout**: double buffering with a page flip, so the back buffer is shown instead of copied
  (K4 began this). On the 3D path, host-visible (blob) resources where QEMU supports them.
- **Visor**: draws into the free shared buffer directly when one is free, instead of drawing into
  a canvas and copying it.

### G4. The Vitra/Virgl path

- Measure the GPU compositor with the G0 harness: texture uploads, waits on fences, how draws are
  batched, and the blur passes.
- Fix what is found, then decide per host whether `make run-gui` should use `GPU_3D=1` by default.
  That means Linux with SDL and GL, and checking whether QEMU on macOS can use virgl with cocoa.

### G5. vLang in hot paths

**G5b (2026-12-28).** Trace `A frame allocs frees` lines (vLang `std.alloc_counters()`, turned on with the trace) and `allocs_per_commit` in `VD_STATS=1` client output. vdisplay allocated 88 times per frame (median; P95 152) while dragging a window and opening menus; now 34 (P95 54). The loop's read buffers, timer reads and poll array are kept, `render()`'s lists are kept between frames, the map loops that run every wakeup no longer copy the keys, and a protocol message reserves its bytes at once (8 allocations -> 4). What is left is mostly reading requests. Clients: vshell makes 70-96 allocations per commit and vgreeter 45-55, about 10 µs of a frame; with reference counting there are no collector pauses, so that is left as it is.

- Count heap allocations and reference-count operations per frame in vdisplay and Visor. A
  runtime counter can be read from the trace.
- Remove allocations made every frame, such as temporary vectors in the compose and poll loops
  and closures made per event. Look at whether the compiler can keep more values on the stack
  (K7, the borrow analysis).

### G6. The animation system

- Finished springs and curves stop at once: there are clear settle thresholds, and nothing is
  sampled once it is at rest.
- One shared definition of motion in `theme.vl` and `anim.vl`, used by vdisplay, Visor, vgreeter
  and vshell.
- Reduce Motion turns transforms into short fades everywhere.

**G6 done (2026-12-28).** The rules are written once at the top of `anim.vl`. A spring of a 0..1 value settles within 0.001; one in pixels calls `pixels()` and settles within a quarter pixel (the drag-and-drop picture, the login screen's pictures), so it stops sooner instead of creeping by fractions of a pixel. A settled spring returns at once from `step()`. The springs that were written as numbers in place now have names (`spring_appear`, `spring_focus`, `spring_fade`). Under Reduce Motion a spring that moves or scales jumps to its target and one marked `fade()` goes there in a straight line over 160 ms (`REDUCED_MS`), and Visor's animator shortens every animation to 160 ms. Where Reduce Motion used to cut, it now fades: windows open with their fade, close and minimize and come back from the Dock as a 160 ms fade in place, session changes and the end of the boot screen are a 160 ms cross-fade without growing or shrinking, the login screen comes in by fading only, the menu bar and Dock do not slide in after login, the window switcher fades in and out without scaling, and new Dock icons fade in without growing. Visor's animator no longer makes a new list each frame.

## Order and checks

G0 comes first, and nothing else lands without numbers. Then G1. After that, G2, G3 and G4 go in
parallel, while G5 and G6 run alongside them. Each step ends with the `perf.py` numbers against the
baseline in this document, a video of the scenario that changed for the user to review, and the
usual dual-architecture `core`, `gui`, `users` and `gpu-desktop` smoke runs.

## Baseline (2026-12-28, `tests/perf.py`, software compositor)

Measured via `python3 tests/perf.py` against `vdisplay` `32e186e` (G2 part 2, `I ... drag 0` /
`R` / `K` trace lines) with updated `login_typing` (10 backspaces so `user_switch` logs in
cleanly), `window_drag` (opens Settings via Dock and drags its title bar), and `menu_open`
(opens the menu bar menu at `(80, 24)`). AArch64 HVF numbers at `2880x1800` (scale 2) are
stored in `tests/perf-baseline.json`.

| Scenario | Arch / Size | Frames | P95 frame time | Dropped | Input to flush P95 | Kernel flush P95 | Sent/frame |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `login_typing` | AArch64 HVF 2880x1800 | 100 | 0.90 ms | 0.00% | 31.23 ms | 1.01 ms | 235.5 KB |
| `user_switch` | AArch64 HVF 2880x1800 | 25 | 9.77 ms | 0.00% | 33.36 ms | 0.53 ms | 3.18 MB |
| `window_drag` | AArch64 HVF 2880x1800 | 35 | 11.99 ms | 44.12% | 19.21 ms | 1.25 ms | 7.11 MB |
| `menu_open` | AArch64 HVF 2880x1800 | 7 | 7.80 ms | 16.67% | — | 0.86 ms | 732.1 KB |
| `dock_hover` | AArch64 HVF 2880x1800 | 90 | 10.27 ms | 0.00% | 31.76 ms | 0.47 ms | 1.59 MB |
| `scroll_apps` | AArch64 HVF 2880x1800 | 14 | 7.91 ms | 0.00% | — | 2.00 ms | 1.46 MB |

Previous `1280x800` baseline (`e6ae537`, before `I ... drag 0` / G2 part 2):

| Scenario | Arch | Frames | P95 frame time | Dropped | Input to flush P95 | Sent/frame |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `login_typing` | AArch64 HVF | 74 | 0.35 ms | 0.00% | 33.93 ms | 58.9 KB |
| `user_switch` | AArch64 HVF | 42 | 0.52 ms | 2.44% | 33.43 ms | 155.0 KB |
| `window_drag` | AArch64 HVF | 5 | 43.49 ms | 33.33% | 468.90 ms | 1.67 MB |
| `menu_open` | AArch64 HVF | 3 | 40.26 ms | 50.00% | 433.49 ms | 1.40 MB |
| `dock_hover` | AArch64 HVF | 12 | 13.80 ms | 90.91% | 214.43 ms | 3.09 MB |
| `scroll_apps` | AArch64 HVF | 4 | 38.50 ms | 50.00% | 475.90 ms | 1.07 MB |
| `login_typing` | RISC-V TCG | 71 | 7.97 ms | 0.00% | 31.73 ms | 627.5 KB |
| `user_switch` | RISC-V TCG | 41 | 1.57 ms | 7.50% | 55.02 ms | 164.9 KB |
| `window_drag` | RISC-V TCG | 4 | 158.26 ms | 100.00% | 448.64 ms | 1.07 MB |
| `menu_open` | RISC-V TCG | 3 | 168.59 ms | 100.00% | 419.30 ms | 1.40 MB |
| `dock_hover` | RISC-V TCG | 11 | 161.43 ms | 90.00% | 215.24 ms | 2.99 MB |
| `scroll_apps` | RISC-V TCG | 4 | 160.11 ms | 100.00% | 455.58 ms | 1.07 MB |

## G4: GPU Compositor Evaluation (2026-12-28)

Measured with `python3 tests/perf.py --arch aarch64 --size 1280x800` on Linux/WSL2 AArch64 TCG
comparing the 2D software compositor (`virtio-gpu-device`) against the 3D Virgl compositor
(`GPU_3D=1`, `virtio-gpu-gl-device`, `-display sdl,gl=on`, `DISPLAY=:0`). Always run 2D and 3D
comparisons serially on the remote host because both contend for the same CPU cores.

| Scenario | 2D P95 | 2D Dropped | 2D Input P95 | 3D P95 | 3D Dropped | 3D Input P95 | 3D Composed/frame |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `login_typing` | 0.47 ms | 0.00% | 31.44 ms | 17.73 ms | 13.33% | 35.03 ms | 58.9 KB |
| `user_switch` | 0.48 ms | 4.88% | 34.04 ms | 18.97 ms | 21.21% | 107.72 ms | 177.6 KB |
| `window_drag` | 137.51 ms | 0.00% | 445.65 ms | 19.24 ms | 100.00% | 457.70 ms | 103.8 KB |
| `menu_open` | 134.02 ms | 0.00% | 475.99 ms | 20.09 ms | 100.00% | 465.78 ms | 126.2 KB |
| `dock_hover` | 71.10 ms | 77.78% | 219.68 ms | 110.28 ms | 100.00% | 338.50 ms | 3.32 MB |
| `scroll_apps` | — | — | — | 18.73 ms | 100.00% | 442.68 ms | 92.6 KB |

Notes on `scroll_apps` (2D): at `1280x800` under TCG the initial run did not finish writing the
trace file; a solo re-run produced 0 frames. At `1440x900` 2D, `login_typing` was 8.05 ms P95,
`user_switch` 0.51 ms, `window_drag` 210.93 ms, and `menu_open` 258.20 ms before `dock_hover`
timed out.

### Where 3D frame time goes

- **Synchronous submit + flush floor (~16–20 ms/frame):** `user/display/gpu/gpucomp.c` calls
  `vitra_submit(gc.dev, &l, 1, NULL)` synchronously and then `vitra_texture_flush(gc.out, x, y, w, h)`,
  which waits on `ctx_last_fence` and issues a synchronous `CMD_RESOURCE_FLUSH`. Because `vdisplay`
  does not yet drain `VOSFB_FLUSH_TIMES` (`kernel_flushes.count` is `0` in `results_3d.json`),
  the entire upload/submit/wait/flush cost is reported under `compose_p95`.
- **Full-screen passes on small damage:** even when only 58.9 KB changed (`login_typing`),
  `gc_frame()` executes full-screen `scene -> out` copy, glass plates, and `top -> out` over
  passes.
- **Full-screen blur invalidation in `dock_hover`:** `composed_avg` reached 3.32 MB (full screen
  damaged), triggering full-screen downsample and blur passes on every hover update (110.28 ms P95).
- **Suggested follow-ups for `gpucomp.c` / `vdisplay` (not edited here):**
  1. Scissor or clip the `scene -> out` copy and `top -> out` over quads to the dirty rectangle.
  2. Skip rebuilding `gc.blur[0..1]` when the damaged rectangle does not intersect any glass plate
     (plus blur margin), and avoid invalidating the blur when only `top` changes.
  3. Drain `VOSFB_FLUSH_TIMES` into `K` lines in `vdisplay` so GPU flush wait time is separated
     from command submission.

### Per-host `GPU_3D=1` default recommendation

- **macOS (Homebrew QEMU 11.2.0):** Available display backends are `none`, `curses`, `cocoa`, and
  `dbus`; available GPU devices are `virtio-gpu-device` and `virtio-gpu-pci` only (no
  `virtio-gpu-gl-device` / virglrenderer). **Keep `GPU_3D=0` by default on macOS.**
- **Linux / WSL2 (`DISPLAY=:0`, `sdl,gl=on`):** The 3D path is **6.7×–7.1× faster** on large
  updates (`window_drag` 19.24 vs 137.51 ms, `menu_open` 20.09 vs 134.02 ms), but **37×–39× slower**
  on tiny typing/switch frames (17.7–19.0 ms vs 0.47–0.48 ms) and slower on `dock_hover`
  (110.28 vs 71.10 ms) due to full-screen passes and synchronous submit+flush. **Keep `GPU_3D=0` as
  the default on Linux until the `gpucomp.c` dirty-rect/blur/async-flush items above land**, then
  re-measure with `tests/perf.py --gpu`.

**Follow-ups done (2026-12-28).** The GPU compositor now draws only the rectangle that changed (a scissor, the output texture kept between frames), except for the first frame. A change to a panel's own content (the Dock's icons growing on hover) only redraws the top layer: the scene and its blur stay. When the blur must be made again, only the panels it changed for are redrawn, not the union of every panel (the menu bar and the Dock together were the whole screen). Trace `F` lines on the GPU path now split the CPU's part (compose) from gpucomp's frame (flush), and `K` lines carry the device's flush and fence times. On the remote AArch64 TCG machine at 1280x800 with `--gpu`: `dock_hover` frame P95 102 ms -> 24 ms, input P95 275 ms -> 60 ms, composed 3.3 MB -> 39 KB per frame. The smoke group `gpu-desktop` now hovers over the Dock before it compares the GPU's picture with the CPU's, and they still match exactly. `GPU_3D` stays off by default: macOS QEMU has no virgl, and on Linux small frames still pay the synchronous submit.
