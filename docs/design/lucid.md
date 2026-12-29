# Lucid: the vOS design language

Lucid is how vOS looks. It aims to be clear, quiet and geometrically consistent. The tokens live in one place, `user/display/theme.vl`. Visor's controls, the shell (`vshell.vl`, `menu.vl`), the window server (`vdisplay.vl`, `gpu/glass.vsl`) and the system apps read them from there. The design canvas, with diagrams of every rule below, is the "vOS design language" artifact (draft v3, 2026-12-28).

Lucid shares some things with the Vime apps:
- the brand blue `#2474F5`;
- the five springs;
- capsule buttons;
- the 2 pt selection ring;
- the copy rules.

Vime's sky gradient and glow stay in Vime. Vime is an app; vOS is the system the apps run on.

## Rules

1. **Corners are G2-continuous.** Every corner is a quarter of the superellipse |u|³ + |v|³ = 1, with no exceptions. That covers windows, cards, menus, capsules, switch knobs, icon tiles and the switcher. `Canvas.round_rect` and `Painter.round_rect` take a radius r and reach 1.8 r along each edge. The window frame's `RADIUS` and vdisplay's `fill_rr` take the reach itself.
2. **Corners are visually concentric.** When one rounded shape sits inside another, the two corners share a centre of curvature. That centre lies 0.603 of the reach from each edge, which gives:
   - R_inner = R_outer − 1.66 × inset, in reach;
   - r − 0.922 × inset, in round_rect radius (`theme.concentric(r, inset)`).

   The inner shape need not be centred. Only its corner must follow the outer one.

   Capsules are the exception. Two superellipse corners meeting at the middle of a capsule have no curvature where they meet, so such an end looks flat and the capsule looks boxy. A capsule's end is instead a circular arc around the tip, of radius 0.49 of the height. The straight edges ease into it along a 20° clothoid, whose curvature grows from 0, so the end is still G2 but round (`cap_cover` in `paint.vl`). Something inset evenly inside a capsule is itself a capsule, like a segmented control's thumb, or a circle, like a switch's knob or the pop-up button's chevron disc. It is never a rounded square derived with `concentric`.
3. **Irregular shapes take a hull first.** For a group of shapes, such as an icon with a badge or a panel that grows, blur the group and threshold it to get one smooth outline. Then offset around that outline, the way the Dynamic Island does.
4. **There are two radii, the capsule, and the icon curve.** Everything else is derived from them.

   | Token | round_rect radius | Reach | Used for |
   |---|---|---|---|
   | `CORNER_OUTER` | 12.2 | 22 | windows, cards, grouped rows, menus, popovers, alerts |
   | `CORNER_INNER` | 7.8 | 14 | what sits `INSET` (5) inside an outer corner: menu items, selected rows, thumbnails |
   | `CAPSULE` / `capsule(h)` | h / 3.6 | h / 2 | buttons, fields, switches, segmented controls, badges, progress bars |
   | `icon_corner(side)` | side × 300 / 824 / 1.8 | side × 0.364 | app icons, symbol tiles |

   A container that holds icons derives its corner from the icon with `concentric`. This covers the Dock (plate reach 0.54 × plate height), notification banners (reach 33.3 around a 44 pt icon 8 in) and the window switcher (reach 30, with the chosen box at 30 − 1.66 × 10). Visor still offers rounded rectangles of any radius.
5. **The system is neutral.** The greys carry no hue. Glass only blurs and bends what is behind it. It adds no colour, no saturation boost, no colour fringes and no coloured or graded light; it has one even neutral rim at most. Colour comes only from the accent, the status colours and the user's content and wallpaper.
6. **One accent.** It marks what can be clicked and what is chosen. The default is Vime blue. The others come from Vime's sweep, plus green, teal and graphite. Status colours always come with an icon or a word.
7. **Text must fit.** A control is sized from its longest label. A segmented control gives every segment the widest name plus 12 on each side. If that is too wide, it becomes a pop-up button. Labels and buttons have no full stops.
8. **Motion.** Use Vime's five motions, named in `anim.vl` (and as `kit.SNAP` and so on in Visor). Under Reduce Motion, movement becomes a short fade.

   | Motion | Curve | Used for |
   |---|---|---|
   | snap | spring, response 0.30 s, damping 0.86 | selection marks, switches, thumbs, a chosen picture growing, scrolling |
   | settle | spring, 0.45 s, 0.86 | things changing place or state: banners, the Dock's icons sliding, rows coming in |
   | pop | spring, 0.35 s, 0.55 (overshoots) | small things popping in: badges, a dropped icon |
   | float | spring, 1.15 s, 1.0 | large things moving far |
   | draw | ease-out over 0.38 s (`DRAW_S`) | strokes drawing themselves, and the cross-fades of logging in, locking and switching users, which must end at a known time |

   What follows the pointer, such as the Dock's magnification, is not a motion but lags it a little (`spring_track`). Fades are not movement: something appearing or going where it is takes `theme.FADE_QUICK_MS` (120 ms, a menu or a hover) or `theme.FADE_MS` (200 ms). Typing shows at once: a password dot is there whole in the next frame.

## Controls

- **Switch.** A 38 × 22 capsule track. The knob is an 18 pt circle, 2 inside the track on every side.
- **Segmented control.** A 28 pt capsule slot. The chosen segment's thumb is a capsule 2 inside the slot. The chosen label is bold.
- **Pop-up button.** A 28 pt capsule. The chevrons sit on an accent circle 4 inside its round end.
- **Buttons and fields.** Capsules. A field's text starts 12 in. A focused field has a 2 pt accent ring, with the field concentric inside it.
- **Sidebar.** The flat symbol tiles from before, with tints per pane and corners on the icon curve. The chosen row is a wash of the accent with `CORNER_INNER`, and its title stays in the text colour.
- **Notification centre.** A click on the clock opens it, a menu 360 wide under the right end of the menu bar with a menu's plate and veil. It lists this session's notifications, newest first: the app's 32 pt icon, its name and how long ago, the title in bold and a line of text. The row under the pointer has a wash with the inner corner, and a click clears it; Clear All clears them all. A blue dot left of the clock means notifications came since the centre was last open.
- **Notification banner.** 360 wide. The app's own `.vicon` is 44 pt, 8 in from the top left. The app's display name is not upper-cased, with "now" on the right, the title in bold and two lines of text. The corner is concentric with the icon's tile.

## Fonts

Chosen by the user from rendered sheets:

- **Interface: MiSans** (Xiaomi, the MiSans licence agreement), Regular, Medium and Semibold, for Latin and Chinese alike, so the two share one design. Chosen over Source Sans 3 with HarmonyOS Sans and over Source Han Sans after side-by-side renders (2026-12-29). Its files are fetched at build time and never kept in the repository; Settings, About says that MiSans is used, as the agreement asks. Source Sans 3 stays on the disk; `text.open` still sets it 10% larger, since its capitals are 0.66 em against most faces' 0.72.
- **Chinese: HarmonyOS Sans SC**, Regular, Medium and Bold, the fallback for every face in the weight nearest that face's (`vd_font_file.c`), so bold titles have bold Chinese. It is neither tall and narrow, like Noto Sans CJK, nor wide. **LXGW Neo XiHei** (IPA licence, one weight) is the other choice, set in Settings, Appearance (`chinese_font`).
- Huawei's licence lets HarmonyOS Sans be bundled unmodified, with its agreement kept beside the files and a notice in the software that it is used. The notice is in Settings, About, always, because the fonts are installed whichever is chosen; Appearance repeats it while HarmonyOS Sans is chosen.
- **Terminal: Noto Sans Mono**, from Droid Sans Mono, by the designer of Andale Mono. **Inconsolata**, after Consolas, is the other choice, set in Settings, Appearance (`terminal_font`). It is set 15% larger.

Fonts that were tried and turned down: Inter, Geist (letters squashed), IBM Plex Sans (weak at small sizes), Noto Sans CJK (too tall), Resource Han Rounded (too wide, unclear at small sizes), WenQuanYi Micro Hei (no bold), JetBrains Mono.

## Chinese text

Punctuation that the Latin and Chinese fonts both have (curly quotes, the middle dot, dashes and the ellipsis) takes the Chinese font's shapes in Chinese text, with its full-width forms (`fwid`), and the Latin font's shapes elsewhere. Which it is goes by the characters around it, and a closing quote follows its opening one, so a pair always matches (`vd_font_file.c`).
