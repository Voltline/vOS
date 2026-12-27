# Visor

Visor is vOS's own UI framework, written in vLang and shipped only in vOS's sysroot. It is built in
layers, and each layer is usable alone:

| Layer | Module | What it gives | State |
| --- | --- | --- | --- |
| V1 | `visor.core` | Windows, the run loop, events, drawing only what changed | done |
| V2 | `visor.kit` | A view tree, layout, focus, and the core controls | done |
| V3 | `visor` | Declarative views over the same tree: state, bindings, reconciliation | planned |
| V4 | | A Vitra backend, animations, the desktop's programs moved over | planned |

Visor talks to `vdisplay` over its socket protocol ([display-protocol.md](display-protocol.md)) through
the `display` module, and draws with `paint` and `text`.

Sources: `user/visor/visor/`; tests in `user/visor/tests/`, examples in `user/visor/examples/`.
Programs build with `-I user/visor -I user/display` and link `-lvosdisplay -lfreetype` (see the
Makefile's Visor rules).

## visor.core

```vlang
import paint;
import visor.core as vc;

class Hello implements vc.Content {
    let win: vc.Window;
    func draw(c: paint.Canvas, dirty: vc.Rect) {
        c.fill(0, 0, this.win.width, this.win.height, u32(0xffffffff));
    }
    func handle(e: vc.Event) -> bool { return false; }
    func prepare() { }
}

func run() -> error {
    let app = try vc.open();
    let h = new Hello();
    h.win = try app.window(320, 200, "Hello", 0, h);
    return app.run();
}
```

**Points.** Every position and size is in points. A window draws at the screen's scale (2 on a
HiDPI screen), and the canvas it gets multiplies by it. When the scale changes, the window keeps its
size in points, is drawn again, and gets `ScaleChanged`, where it opens its fonts again
(`app.font(face, size, scale)` keeps one of each).

**Drawing.** A window does not draw when it likes. It marks what changed with `invalidate(rect)`
(or `invalidate_all()`), and at the end of each turn of the run loop Visor calls the content's
`draw(canvas, dirty)` once per dirty rectangle, with the canvas clipped to it, and sends only those
rectangles to the server. A window whose last frame is not on screen yet waits for it, so a busy
program draws at the screen's rate and no faster.

The dirty `Region` keeps up to four rectangles. A new one merges with any it overlaps or nearly
touches (when the union wastes little), so two small changes in opposite corners are drawn as two
small rectangles, not one covering the window.

Before each frame Visor calls `prepare()`, where a program lays out what changed size and
invalidates what moved; nothing is drawn while the last frame is still on its way to the screen.

**Events.** `handle(e)` gets the window's events in points: `Resize`, `Close`, `Focus`,
`PointerEnter`, `PointerLeave`, `PointerMove`, `PointerDown`, `PointerUp`, `Scroll`, `KeyDown`
(repeating while held), `KeyUp`, `Menu`, `ScaleChanged`. It returns true if it used the event. A
`Close` it does not use closes the window; the run loop ends when the last window has closed. A
`Resize` has already resized the window (no smaller than `set_min_size()`) and marked it all dirty.

**Full-size content.** `app.window(w, h, title, vc.FULL_CONTENT, content)` gives a window whose
content fills the whole frame: the server draws no title bar, only the three buttons over the
content's top left. `set_drag_regions([rects])` says where a press moves the window; without any,
the top strip does.

**The run loop.** `app.after(ms, f)`, `app.every(ms, f)` and `app.cancel(id)` run timers;
`app.watch(fd, events, f)` calls `f(revents)` when a descriptor is ready; `app.quit()` stops. The
same `Loop` works without a window server (`vc.new_loop()`, `loop.run()`), for tools and tests.

The example `visor_hello` (on the image as `/usr/bin/visor_hello`) shows a full-size content window
with a sidebar, a button, and a clock that redraws only its own corner.

## visor.kit

```vlang
import visor.core as vc;
import visor.kit as kit;

func run() -> error {
    let app = try vc.open();
    let col = kit.vstack(12);
    col.padding = 20;
    let status = kit.label("Not pressed");
    col.add(status);
    col.add(kit.button("Press", func() { status.set_text("Pressed"); }));
    let host = try kit.window(app, 320, 200, "Hello", 0, col);
    return app.run();
}
```

**Views.** A `View` has a `frame` in its parent's coordinates, children drawn over it, and a weak
reference to its parent. Subclasses override what they need:

| Method | Called |
| --- | --- |
| `measure() -> Size` | for the preferred size; `fixed_w`/`fixed_h` override it |
| `layout()` | after the view changed size: place the children with `set_frame()` |
| `draw(p)`, `draw_over(p)` | under and over the children, in the view's own coordinates, clipped to it |
| `pointer_down(button, x, y) -> bool` | true takes the press: the view then gets `pointer_drag` and `pointer_up` |
| `pointer_move`, `hover(on)`, `scroll(dx, dy) -> bool` | hovering, entering and leaving, the wheel |
| `key_down(code, ch, mods) -> bool` | at the focused view first, then its parents |
| `focusable()`, `focus_changed(on)`, `cursor()` | the focus chain and the pointer shape |

A view that changes calls `invalidate()` (or `invalidate_rect(r)` for part of it), and
`needs_layout()` when its size may have changed; the host lays out before the next frame
(`prepare()`), and draws only the views that cross a dirty rectangle.

**The host.** `kit.window(app, w, h, title, style, root)` opens a window showing a tree. It hit-tests
presses (the deepest view under the pointer, its parents in turn until one takes it), gives the
focus to the first focusable view under a press, moves it with Tab and Shift+Tab in tree order, and
sends keys to it. `on_menu` and `on_close` take the window's menu items and close button.
`kit.headless(w, h, scale)` makes a host with no window, whose `render(canvas)` draws what changed:
the tests drive it with events and look at the pixels.

**Layout.** `kit.vstack(spacing)` and `kit.hstack(spacing)` place their children in a column or a
row, `padding` inside, aligned across with `align` (`START`, `CENTER`, `END`, `FILL`). A child's
`flex` shares out the space left over; `kit.spacer()` is an empty view with flex 1. Any view can
lay out its children itself in `layout()`.

**Controls.** `label`, `title`, `button` (`primary` for the default action), `checkbox`,
`slider`, `text_field` (a caret, UTF-8 editing, `on_change` and `on_submit`), `list` (rows of text,
the selection, the keyboard, the wheel; only the rows on screen are drawn), `scroll_view` (one child
as tall as it likes), `separator`, `box`. They draw with the `Theme` (`kit.light()`).

`visor_kitdemo` puts them together: a sidebar under the window's buttons, a form, and a list.

## What comes next

V3 is the declarative layer over the same views: state that redraws what depends on it, and views
described as values that a reconciler maps onto the tree. It reads best with language features vLang
does not have yet: named and default arguments, trailing closures, and property wrappers. Each is
proposed to vLang on its own before Visor depends on it. V4 adds a Vitra backend, animations, and the
desktop's programs moved over. Text selection and the clipboard in text fields, and a dark theme,
come with V3.
