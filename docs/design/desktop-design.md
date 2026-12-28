# Desktop Design Pass (Phase 30, 2026-12-27)

The kernel has gone far; the desktop now needs a designed look and feel. This plan covers the four points the user raised (icons, System Settings, motion at login and session changes, the resize bug) and what a survey of the code found next to them. All of it is Claude's. Phase 29 stays on hold.

## What the survey found

- **Icons.** Every icon is drawn in code with round rectangles, discs and lines: Dock tiles in `vshell.vl` `draw_icon` (if/else on the app id, a gray letter tile for anything unknown, so `vmon` shows "V"), three file types in `vfiles.vl`, text "<" and "^" for toolbar buttons, a text-only settings sidebar, 1-bit ASCII-art cursors scaled by nearest neighbour, and title-bar marks plotted without anti-aliasing. `paint.vl` has no paths, curves, polygons, radial gradients or masks; `image.vl` reads only PPM and BMP and drops alpha. The bundle `icon` key is parsed and never used. There is no icon asset anywhere in the image.
- **Settings.** `vprefs` is a 680x460 window with a text sidebar and six thin panes (four wallpaper swatches, 20 time zones, at most three users, read-only resolution, glass/Reduce Motion/Dock size, natural scrolling). Settings live in `desktop.conf` (system, then user), are written by `vsettings`, and are applied by `RELOAD_SETTINGS`; only `vdisplay`, `vshell` and `vclock` read them, and the greeter reads none.
- **Login and sessions.** The greeter draws each typed character as a static dot, with no caret, no shake on failure and no progress. Logging in, locking, switching users, logging out and unlocking are all a one-frame desk swap in `vdisplay.switch_session`; the desktop then appears empty while `vshell` maps its panels. `anim.vl` already has springs and cubic curves, and `vdisplay` already has window snapshots ("ghosts") for minimize and close.
- **Resize bug.** The resize band is a square ring 5 pt *outside* the frame's rectangle, while the frame has 22 pt rounded corners. Near a corner the grab point sits about 13 pt away from the visible curve, out in empty space, roughly where the old drop shadow used to be; the transparent pieces cut off by the corners also still count as the window.

## Design principles

1. **One material.** The desktop already uses frosted glass for the menu bar and Dock; icons, menus, sheets and the greeter use the same material: a tinted, blurred layer with a bright top rim.
2. **Everything drawn from vectors** at the screen's scale, so HiDPI is sharp and icons can be tinted for dark mode and accent colours.
3. **Motion explains where things go.** Every state change animates from where the user's eye is; nothing pops. Reduce Motion turns movement into short cross-fades, never into nothing.
4. **Original artwork.** macOS, GNOME, Fluent and Material are references for proportions and rules, not for shapes to copy.

## D0. Fixes first

- Resize hit test against the rounded shape: a band that straddles the visible edge (4 pt inside, 4 pt outside, doubled at scale 2), corner zones measured along the curve, and the cut-off corner pieces passing clicks through.
- Anti-aliased title-bar marks, and cursors drawn from vectors at the screen's scale with a soft shadow.

## D1. Foundations

- **Vector painting in `paint.vl`:** paths with lines and quadratic/cubic curves, non-zero and even-odd fill with analytic coverage, strokes with joins and caps, linear and radial gradients with several stops, a clip mask, and a Gaussian-like blur for shadows and glass. SIMD where it pays (Phase 28's `simd<u32, 8>`).
- **`.vicon` format:** a small text description (layers of paths, gradients, opacity, a "glyph" layer that takes the tint), rendered at any size at run time and cached per size. Light, dark and tinted variants come from the same file.
- **PNG decoding** (inflate in vLang) for wallpapers, photos in `vview`, and user pictures.
- **Theme tokens** in one module (`visor.theme`, used by Visor apps and by `vshell`/`vdisplay`): colours for light and dark, an accent colour, radii, spacing, type sizes, and the motion table below. A system-wide dark mode follows from it.
- **Icon lookup:** bundles name their icon, `/usr/share/vos/icons/<id>.vicon` covers the system programs, and the Dock, `vfiles`, menus and the switcher all ask the same lookup.

**Status (2026-12-27): D0 and D1 done.** `vector.vl` (exact signed-area coverage, curves, strokes, linear and radial gradients, masks, blur and shadows, SVG path data), `png.vl` (inflate, all colour types, palettes, tRNS, Adam7), `vicon.vl` (format, renderer, cache, lookup in `/usr/share/vos/icons`), `theme.vl` (palettes for both appearances, eight accents, radii, spacing, type and motion; Visor's light and dark themes now come from it), vector cursors drawn at the screen's scale, and `vector_test` in the core smoke group. The light appearance's accent is now `#007aff`. (Superseded by Lucid, `docs/design/lucid.md`: Vime blue `#2474f5`, neutral greys, two radii and the capsule.)

## D2. The icon set

Style **B, soft depth** (chosen 2026-12-27 from the samples in [icon-directions.html](icon-directions.html)): light, slightly rounded objects on a squircle tile, a top-left light, soft contact shadows and gentle gradients, closer to illustration than to a flat glyph. Rules for the whole set:

- One tile shape (a continuous-curvature squircle on a 1024 grid, content within an 824 safe area), one light direction, one shadow recipe.
- Objects are recognisable things (a terminal window, a folder, a dial, a framed photo, a page and pencil), each with at most three materials (paper, metal, glass, coloured plastic).
- Dark mode darkens the tile and keeps the object; a tinted mode is left for later.
- Symbols for toolbars and menus stay single-colour line glyphs, so B applies to app, file and greeter icons only.

This needs more drawing work than A or C, so D2 is the largest step and its icons arrive in two rounds: the Dock apps first for review, then files and the rest.

- **Apps:** Terminal, Files, Settings, Clock, Viewer, Editor, Lens, Activity Monitor, Vitra demos, and a generic app icon.
- **Files:** folder (plus Home, Desktop, Documents, Downloads, Pictures), text, source code (`.vl`, `.c`, `.vsl`), image, archive, executable, app bundle (shows its own icon), disk, trash.
- **Symbols:** about 60 single-colour glyphs on a 16/20/24 pt grid for toolbars, menus, the settings sidebar, status items and alerts (back, forward, up, search, view modes, share, volume, network, lock, power, user, and so on).
- **Cursors:** arrow, I-beam, hand, resize in eight directions, move, busy (animated), not-allowed, crosshair.
- **Greeter:** user pictures (chosen from a set or an image), falling back to an initial on the user's colour.

**Status (2026-12-27): D2 done** (`672ae16`, `c0b9eb1`). Dock app icons; 18 file icons (`vicon.file_kind()` picks one, Files draws them); 84 symbols in `/usr/share/vos/icons/symbols` on a 24 grid, drawn in any colour with `Cache.symbol(name, size, argb)`; 8 user pictures in `/usr/share/vos/pictures`, the greeter showing `/var/lib/vos/users/<name>.png` or `.vicon` when a user has set one; app icons in the Alt+Tab switcher. The cursors were done in D1.

## D3. Motion

Motion table (shared through the theme): *quick* 120 ms, *standard* 240 ms, *emphasized* 400 ms, springs from `anim.vl` for anything the pointer drags.

- **Password field:** a caret that blinks; each dot grows in with a small spring and shrinks out on delete; a wrong password shakes the field (a damped spring, about 400 ms) and clears it; a spinner replaces the arrow while checking.
- **User picker:** the chosen avatar grows and centres; the others slide aside.
- **Log in:** the greeter's blur eases back to the sharp wallpaper while the avatar and field fade and shrink toward the centre; then the menu bar slides down, the Dock rises, and restored windows scale from 96% to 100% one after another. `vdisplay` holds the reveal until the panels are mapped, so the desktop never shows half-built.
- **Lock:** the desktop blurs and dims in place, the clock drops in.
- **Switch user:** both desks are visible during the change; the old one moves back and away while the new one comes forward (a depth slide, about 500 ms).
- **Log out and shut down:** windows close with their ghost animation, then the screen fades to the greeter, or to black with the vOS mark.
- **Boot:** a splash with the vOS mark and a thin progress bar from the kernel console to the greeter, in place of text.
- **Desktop at large:** menus and context menus open with a short fade and scale from where they were invoked, sheets slide from the title bar, alerts bounce in once, and window open, close, minimize and full screen get one consistent set of curves.

**Status (2026-12-27): D3 done** except the alert bounce and sheets (no sheets yet). Greeter: blinking caret, dots that spring in and shrink out, a damped shake on a wrong password, a spinner while checking, the clock dropping in and the users rising when the screen shows, picture sizes that spring. `vdisplay`: session changes lay a picture of the old screen over the new one (to the login screen the desk shrinks back and fades; logging in the login screen grows away, held until the menu bar and Dock are up, then they slide in and the windows fade in one by one); a boot splash (`vdisplay --splash`, from launchd) with the vOS mark and a progress bar that fades into the login screen; windows open from 94% with a fade; menus fade in the quick duration.

## D4. System Settings

A new `vprefs` on Visor: a sidebar with coloured symbol chips and a search field at the top, grouped inset rows on the right, and standard controls (switches, sliders, segmented controls, pop-up menus, steppers). Search finds any setting by name. Each pane lists what it needs from below.

| Pane | Contents | New work underneath |
| --- | --- | --- |
| About | name, vOS version, CPU, memory, storage, uptime; hostname | reads `/proc`; hostname write |
| Appearance | light / dark / auto, accent colour, glass level, reduce transparency, scroll bars, sidebar icon size | theme tokens |
| Desktop & Dock | wallpaper (built-in or any image, fit mode), Dock size, magnification, position, auto-hide, minimize effect, recent apps | PNG; Dock options in `vshell` |
| Displays | resolution, scale, night colour (warmer at night), GPU compositing | modes over `FBIOPUT_VSCREENINFO`; a colour matrix in the compositor |
| Sound | output volume, mute, alert sound, interface sounds | software gain in the sound path or a mixer ioctl; a small set of sounds |
| Keyboard | repeat delay and rate, layout, shortcuts list | repeat constants become settings; `keymap.vl` |
| Mouse & Trackpad | speed, acceleration, natural scrolling per device, primary button, double-click speed | pointer acceleration in `vdisplay` |
| Network | interfaces, address, DHCP or manual, DNS, hostname | `udhcpc` and `/etc/resolv.conf` through a helper |
| Users & Groups | picture, full name, password, add and remove, automatic login | `vsession` opcodes for delete and full name |
| Lock Screen & Login | lock after idle, require password after lock, show user list, login items | idle timer in `vdisplay`; `autostart` file |
| Date & Time | set date and time, 24-hour clock, time zone with search, network time | `clock_settime` helper; SNTP |
| Accessibility | reduce motion, larger text, pointer size, contrast | theme scale; cursor size |
| Storage & Services | disk use, launchd services with start and stop | `/etc/launchd` |

Every program reads settings through one module and reloads on `RELOAD_SETTINGS`, the greeter included (it follows time zone, accent, dark mode and Reduce Motion).

**Status (2026-12-27): D4a part 1 done.** `vprefs.vl` is now the shell: a sidebar of 13 panes in five groups, each with a coloured tile and a white symbol, a search field over titles and keywords, and the chosen pane on a scrolling right side in the theme's colours (it follows light, dark and the accent at once). Panes are classes extending `rows.Pane` (`id`, `title`, `symbol`, `tint`, `keywords`, `setup`, `shown`, `tick`, `body`), one per file in `user/apps/prefs/pane_<id>.vl`. `prefs/rows.vl` has the shared context (`save`, `say`, `conf`, the palette) and the rows: grouped inset cards, label rows, switches, sliders, segmented controls, pop-up menus, buttons and greyed "not available" rows. Working now: Appearance (light/dark/auto, accent, glass), Accessibility (reduce motion, reduce transparency), Desktop & Dock (wallpaper, Dock size), Displays (resolution, modes, scale, GPU), Mouse & Trackpad (natural scrolling per device), Date & Time and Users (moved over from the old pages), About. Sound, Network, Storage & Services and Lock Screen & Login are placeholders for the Track E8 panes; Keyboard and pointer speed wait for D4b.

**Status (2026-12-28): Keyboard and Mouse & Trackpad done** (D4a part 2 and D4b for input). Keyboard: key repeat rate (2 to 60 a second) and delay (200 to 1500 ms) with a field to try them, the layout from the maps in `/usr/share/vos/keymaps`, and the window server's shortcuts. Mouse & Trackpad: tracking speed and acceleration (for mice that report movement; tablets follow the host pointer), the primary button, double-click speed, natural scrolling per device. `vdisplay` applies all of them at once on `RELOAD_SETTINGS` (keys `key_repeat_rate_hz`, `key_repeat_delay_ms`, `keyboard_layout`, `pointer_speed`, `pointer_accel`, `primary_button`, `double_click_ms`, read through `settings.vl`).

**Status (2026-12-28): the rest of D4, trimmed.** Displays: Night Colour (off, sunset to sunrise as 19:00 to 07:00, or a custom schedule in half hours) with a warmth slider; vdisplay applies it as the screen is shown (green and blue scaled, eight pixels at a time on the CPU, a constant-colour multiply pass on the GPU), so the scene and the blur caches stay as they are, and it looks at the clock every half minute even when the screen is still. Desktop & Dock: magnification on or off and its amount (`dock_magnify`, the icon grows to 1 + that, 1.55 when not set). Accessibility: Increase Contrast (secondary text, separators and outlines toward the text colour, stronger selections, darker window edges in vdisplay), text size (small, default, large, larger: 0.9 to 1.3 times, in every Visor program through its fonts), pointer size (up to what fits the 64x64 hardware cursor: about 2.6 times at 1x, 1.3 times at 2x). Appearance: highlight colour (selections in another colour than the accent) and scroll bars (while scrolling, fading out after, or always). Visor programs now take their theme from the desktop's settings when they open a window (appearance, accent, highlight, contrast, text size, scroll bars), not only System Settings. `vprefs --check` saves each of Claude's seven panes' settings the way the pane does, reads them back through `settings.vl` and puts them back; the `prefs` smoke group runs it. Left out for now: the Dock's position and auto-hide (they need the window server to stop reserving the Dock's area), the minimize effect choice (there is one effect), recent apps in the Dock, sidebar icon size, a resolution switch (QEMU's window size sets the mode), interface sounds from vdisplay and vshell, and the alert bounce.

## D5. Further desktop work (each to be confirmed before it starts)

- **Control Centre** from the menu bar: volume, dark mode, Reduce Motion, network, a few switches; status items for sound and network.
- **Launcher** (Cmd+Space): apps, settings and files by name.
- **Window tiling:** drag to an edge for halves and quarters, double-click the title bar to zoom.
- **Notifications:** banners from programs and a list in the Control Centre.
- **Files polish:** toolbar symbols, a path bar, previews, sizes and dates in list view.

## Order and checks

D0, then D1, then D2 and D3 together, then D4, then D5 item by item. Each step ends with screenshots from the AArch64 desktop for the user to review before the next starts, since these are design decisions; the smoke suite (`gui`, `gpu-desktop`) runs as before, and new pixel tests cover the vector painter and the hit test.
