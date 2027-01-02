# Visor

Visor is vOS's own UI framework, written in vLang and shipped only in vOS's sysroot. It is built in
layers, and each layer is usable alone:

| Layer | Module | What it gives | State |
| --- | --- | --- | --- |
| V1 | `visor.core` | Windows, the run loop, events, drawing only what changed | done |
| V2 | `visor.kit` | A view tree, layout, focus, and the core controls | done |
| V3 | `visor.ui` | Declarative views over the same tree: state, bindings, reconciliation | done |
| V4 | `visor.scene` | Animations, selection and the clipboard, a dark theme, Vitra views, `vclock` moved over | done |

Visor talks to `vdisplay` over its socket protocol ([display-protocol.md](display-protocol.md)) through
the `display` module, and draws with `paint` and `text`.

Sources: `user/visor/visor/`; tests in `user/visor/tests/`, examples in `user/visor/examples/`.
Programs build with `-I user/visor -I user/display` and link `-lvosdisplay -lharfbuzz -lfreetype -lm` (see the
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

**The run loop.** `app.after(ms, f)`, `app.every(ms, f)` and `app.cancel(id)` manage timers.
`app.watch(fd, events, f)` calls `f(revents)` when a descriptor is ready. After `app.quit()`,
`app.run()` closes the remaining windows before returning. Closing a window also dismisses
its context menu and releases the menu callback. The same `Loop` works without a window
server (`vc.new_loop()`, `loop.run()`) for tools and tests.

**async code on the UI thread.** `app.main()` (or `loop.main()`, which also returns an error) is
an `Executor` that runs jobs on the loop's thread, between its events. Any thread may submit to
it: a byte on a pipe wakes the loop, which then runs all the jobs that are queued. Async code
started on it is resumed there after every `await`, so it may touch windows and views:

```vlang
async(on: app.main()) {
    let text = await load(path);   // load runs elsewhere; the window is not blocked
    view.set_text(text);           // back on the UI thread
}
```

The main executor alone does not keep `loop.run()` going; `app.run()` runs while windows are open.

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

## visor.ui

```
import visor.ui as ui;

let cx = ui.context();
let count = ui.state(cx, 0);
let root = try ui.window(cx, app, 300, 160, "Counter") func() -> ui.Node {
    return ui.vstack([
        ui.text(f"Pressed {count.get()} times"),
        ui.button("Press", primary: true) func() { count.set(count.peek() + 1); },
    ], padding: 20);
};
```

A window's content is a function that describes it as a tree of `Node`s, with vLang's named and
default arguments and trailing closures. It is called again whenever state it read has changed.

**State.** `ui.state(cx, value)` makes a `State<T>`. `get()` returns the value and, while a root is
describing itself, records that the root reads it; `set(v)` marks those roots, which describe
themselves again before the next frame, however many changes came first. `peek()` reads without
recording, for actions. vLang has no globals, so the `Context` from `ui.context()` is passed to
`state` and `window`; it knows which root is describing itself.

**Matching.** The new description is matched with the old one position by position. A node of the
same kind updates the view already there, and only what differs is set, so a text field keeps its
focus and its caret, a list its selection, a scroll view its offset. A node of another kind gets a
new view. Stacks hand their children over with `View.set_children`, which keeps the views that stay.

**Nodes.** `text` (`size`, `bold`, `secondary`, `align`), `title`, `button` (`primary`, the action
as a trailing closure), and the controls bound to state: `toggle(title, State<bool>)`,
`slider(State<f64>)`, `field(State<string>, placeholder:, submit)`, `list(items, State<int>,
plain:)`; `hstack` and `vstack` (`spacing`, `padding`, `align`), `scroll`, `spacer`, `separator`,
`space`. The modifiers `grow`, `frame`, `background`, `colored` and `disabled` return the node.

`visor_todo` is a to-do list written this way; `ui_test` checks it without a window server.

**Desktop pieces (2027-01).** `button(..., small: true)` is 22 high with 12 pt text, for rows,
toolbars and inspectors. `switch(State<bool>)` is an on/off switch. `divider(moved)` goes between
two panes of an hstack: dragging it calls `moved` with each step in points, and the program widens
one pane by it. `layers(children)` puts its children over one another (a stack on the new axis
`kit.Z`); `sheet(base, content, width:)` is a sheet over a window's content: the content dimmed
and out of reach under a `kit.Scrim`, the card at the top in the middle. `Host.on_key` gets the
keys no view took, for a program's shortcuts; a menu's shortcut is shown by giving its keys as a
fourth field to `set_menus` ("File\tNew Chat\t1\tCtrl+N").

**visor.panel** gives the Open and Save panels, in a sheet: `panel.open(cx, dir, kinds) func(paths)
{...}` lists a folder (folders first, then the files whose extension is in `kinds`), and
`panel.save(cx, dir, name)` adds a name field. Show `p.node()` with `ui.sheet(base, p.node(),
width: panel.WIDTH)` while it is open; `done` gets the chosen paths, none when cancelled.
`panel.Labels` carries the words in the program's language.

## V4: animation, editing, themes, Vitra

**Animation.** A `kit.Animator` steps running animations once a frame (16 ms) on the application's
loop, and only while some run; without a window server its clock moves with `advance(ms)`, which
tests use. `host.animate(ms, curve, step)` calls `step` with the eased progress, 0 to 1
(`kit.LINEAR`, `EASE_OUT`, `EASE_IN_OUT`, `DECELERATE`); the returned `Animation` can be cancelled
and has a `done` callback. In the declarative layer `ui.animate(state, to, ms:, curve:)` moves a
`State<f64>` there, so whatever reads it is described again each frame; a new animation of the same
state, or a `set()`, stops the running one where it is.

**Text fields** select with Shift and the arrows, Home and End, a drag, or Ctrl+A; typing, Backspace
and Delete replace the selection; Ctrl+C, Ctrl+X and Ctrl+V use the clipboard all programs share
(`app.copy(text)`, `app.paste(f)`: the text arrives later, as the window server answers).

**Themes.** `kit.light()` and `kit.dark()`; `host.set_theme(t)` redraws the window. The window is
filled with the theme's window colour under the views, so a view without a background shows it.

**Vitra.** `visor.scene` is a view that Vitra renders into, at the window's scale, whenever it is
drawn: `scene.scene(func(f: scene.Frame) { ... })` records commands into `f.list` for `f.target`
and `f.depth`; the view submits them and shows the pixels among the other views (link with
`-lvitra`). `scene_test` draws a triangle under a title and checks the pixels.

**Custom views in descriptions.** `ui.view(func() -> kit.View { ... })` puts a view of one's own in a
description: made the first time, then kept while a node of this kind stays at its place.

**vclock** is now a Visor program: the face is a view that draws itself, the date a `ui.text` bound
to a `State<string>` that changes once a day.

## Fixes after review (2026-12-27)

- Mouse buttons arrive from the window server as evdev codes (`BTN_LEFT` 0x110); `visor.core`
  numbers them 1 (left), 2 (middle), 3 (right), as its documentation and the controls expect.
- A click on a button, checkbox, or slider does not take the focus (as on macOS: typing goes on in
  the text field); Tab still reaches them. The first text field has the focus when a window opens.
- A slider, toggle, field, or list at one place bound to another state (switching pages) no longer
  writes its old value into the new state, or the new value into the old one: its callback is off
  while the value is synced. `-1` in a list's state means no row (`ListView.deselect()`).
- `.id(key)` on a node in a stack: it is matched with the view of the same id from the last
  description, wherever it was, so a row keeps its view and the focus when rows before it go.
- State belongs outside the description function: a `ui.state(...)` made inside it is a new
  state each time, so what the user typed into a field bound to it is lost at the next description.
- A watch or timer cancelled by another callback in the same round of the loop is not called.
- A vertical wheel over a slider scrolls what it is in; only a sideways wheel moves the slider.
- Faster descriptions: `set_children` in one pass, no attach for children already in the window,
  fonts cached by size, the same children skipped.

## What comes next

Phase 28 moves `vview`, `vprefs`, and vshell's windows over.
