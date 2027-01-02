# The vOS Display Protocol

`vdisplay`, the vOS window server, owns `/dev/fb0` and every `/dev/input/event*` device. Programs draw into shared buffers and talk to it over a Unix socket. The protocol follows Wayland's model: object ids, requests from the client, events from the server, buffers passed as descriptors, damage, and frame callbacks. It is smaller than Wayland and not wire compatible.

The server is written in vLang (`user/display/vdisplay.vl`). The client libraries are `user/display/display.vl` for vLang and `<vos_display.h>` with `libvosdisplay.a` for C (`user/include/vos_display.h`, `user/lib/vos_display.c`). `user/display/proto.vl` defines every constant below.

## Running it

```sh
vdisplay &            # As root: listens on /run/vos-display
wsdemo                # A vLang client: a window that animates and prints its events
wshello               # The same in C
cc prog.c -lvosdisplay -o prog
```

`vdisplay [--keymap FILE]` loads the keyboard layout from `/usr/share/vos/keymaps/us.map` by default.

### Finding the socket

Clients look in this order:

1. `$VOS_DISPLAY`
2. `/run/vos-display` for root
3. `/tmp/vos-display-<uid>` for other users

`/run` is a tmpfs that the kernel mounts at boot.

### Controls

- A click focuses a window and raises it.
- Drag the title bar to move a window. Drag any edge or corner to resize it; the pointer turns into a double arrow there.
- The three round buttons on the left of the title bar close (red), minimize (yellow), and zoom (green) a window. They act when released over the same button, and show their symbols while the pointer is over them. Zoom fills the free area and toggles back; so does a double click on the title bar.
- A minimized window leaves the screen until a Dock activates it.
- Alt+Tab cycles the focus, and Alt+F4 closes the focused window.
- A held key repeats after 450 ms, 30 times a second; modifiers never repeat.

## Wire format

The socket is `SOCK_SEQPACKET`, so each message is one packet of at most 4096 bytes.

A message starts with an 8-byte header:

| Field | Type |
|---|---|
| object id | u32 |
| opcode | u16 |
| size of the whole message | u16 |

The arguments follow:

- Integers are little-endian i32.
- A string is a u32 length followed by its UTF-8 bytes, padded to a multiple of 4.
- Descriptors travel as `SCM_RIGHTS` in the same packet.

### Objects

- The display is object 1.
- Clients choose the ids of their own buffers, windows, and callbacks, starting at 2. An id is free again once the server sends `DELETE_ID`, or once the client destroys the object.

## Requests and events

### Display (object 1)

**Requests**

| Opcode | Request | Arguments |
|---|---|---|
| 0 | `HELLO` | version (1). This must be the first request. |
| 1 | `CREATE_BUFFER` | new id, width, height, stride, format, plus one descriptor |
| 2 | `CREATE_WINDOW` | new id, width, height, title |
| 3 | `SYNC` | new callback id. Its `DONE` arrives after every earlier request has been handled. |
| 4 | `SET_CLIPBOARD` | length, plus one descriptor when length > 0 |
| 5 | `GET_CLIPBOARD` | new callback id. Its `CLIPBOARD_DATA` carries the clipboard's text. |
| 6 | `WATCH_WINDOWS` | From now on the client gets `TOPLEVEL` and `TOPLEVEL_GONE` for every client's normal windows, starting with those already shown. |
| 7 | `ACTIVATE` | toplevel handle: show the window if minimized, raise it, and give it the keyboard |
| 8 | `SET_ACTIVE_SESSION` | uid (or `-1` for the greeter only). Root only (`SO_PEERCRED`). |
| 9 | `END_SESSION` | uid: disconnect remaining clients belonging to that user. Root only (`SO_PEERCRED`). |
| 10 | `MENU_ACTION` | toplevel handle, item id: tells that window the user chose an item of its menus (it gets `MENU`) |
| 11 | `RELOAD_SETTINGS` | The client's user changed `desktop.conf`: if their session is shown, the server reads its wallpaper again |
| 12 | `START_DRAG` | window, actions, item count, hot x, hot y, icon width, icon height, mimes (one per line), plus the icon's memfd when it has a size. See Drag and drop below. |
| 13 | `DRAG_SET_DATA` | mime, length, plus a sealed memfd with the data when length > 0, and optionally a read-only descriptor of the first file |
| 14 | `DRAG_ACCEPT` | window, action (0 refuses), mime: a target's answer to `DRAG_ENTER` and `DRAG_MOTION` |
| 15 | `DRAG_FINISH` | window, accepted: the target is done with a `DRAG_DROP` |
| 16 | `CLOSE_TOPLEVEL` | toplevel handle: the window gets `CLOSE`, as from its close button (for docks) |
| 17 | `MEMORY_PRESSURE` | level (1 low, 2 critical), available KiB, total KiB, pid, its KiB, its name: memory runs low and pid uses the most (root only: `vsession` sends it); passed on as `MEMORY_LOW` |
| 18 | `TRACE` | mode (1 starts, clearing the log; 0 stops), path: the frame log; on stop it is written to path when path is not empty (root only). See "Frame trace" |
| 19 | `NOTIFY` | app name, title, body: a notification, passed on as `NOTIFICATION`. See "Notifications" |
| 20 | `IM_BIND` | the sender becomes the input method of its user's windows. See "Input methods" |
| 21 | `IM_KEY_DONE` | serial, handled: the input method's answer to `IM_KEY` |
| 22 | `IM_PREEDIT` | context, text, cursor begin, cursor end: the text being composed in that window (empty: none); the cursor in bytes of the text, -1 for none |
| 23 | `IM_COMMIT` | context, text: text for that window to insert, in place of the preedit |
| 24 | `IM_DELETE_SURROUNDING` | context, bytes before, bytes after the window's cursor to delete |
| 25 | `IM_STATUS` | current, sources: the input method's sources, one per line as id, tab, short label, tab, name, and the current one's id; passed on to its user's menu bar as `IM_STATUS` |
| 26 | `IM_SELECT` | id: switch the user's input method to that source, passed on to it as `IM_SELECT` |
| 27 | `MINIMIZE_TOPLEVEL` | toplevel handle: minimize that window, for the shell's Hide |

The formats are `XRGB8888` (1) and `ARGB8888` (2, premultiplied alpha, blended over what is behind). The descriptor of `CREATE_BUFFER` must be a memfd sealed with `F_SEAL_SHRINK` and at least `stride * height` bytes long. The seal keeps the server's mapping from losing pages while it reads them.

**The clipboard.** The server keeps one clipboard of UTF-8 text, shared by all its clients.
- Text travels in memfds, so it is not bound by the 4096-byte message limit. The limit is 1 MiB.
- `SET_CLIPBOARD` takes a memfd holding `length` bytes of text, sealed with `F_SEAL_SHRINK` like a buffer. The server copies the text, so the client may close the memfd. A length of 0 empties the clipboard.
- `GET_CLIPBOARD` asks for the text: see Callback below.

**Events**

| Opcode | Event | Arguments |
|---|---|---|
| 0 | `WELCOME` | version, screen width, screen height, scale (screen pixels per point; see HiDPI below) |
| 1 | `ERROR` | object, code, message. The server disconnects after sending it. |
| 2 | `DELETE_ID` | id |
| 3 | `TOPLEVEL` | handle, state, app id, title: a normal window appeared or changed. State bits: focused 1, minimized 2. |
| 4 | `TOPLEVEL_GONE` | handle |
| 5 | `SCREEN` | width, height, scale: the screen changed size |
| 6 | `TOPLEVEL_MENUS` | handle, menus (as `SET_MENUS`), to watchers |
| 7 | `DESKTOP_BUTTON` | button, pressed, x, y (screen pixels): a press on the bare desktop, to the clients with a menu bar window, for the desktop's context menu |
| 8 | `MEMORY_LOW` | as `MEMORY_PRESSURE`, to the clients with a menu bar window in the shown session |
| 9 | `NOTIFICATION` | uid, pid, app name, title, body: a client's `NOTIFY`, to the clients with a menu bar window in its user's session |
| 10 | `IM_ACTIVATE` | context, purpose, app id: to the input method, when a window of its user that takes text gets the keyboard. The context is the window's handle |
| 11 | `IM_DEACTIVATE` | context: it lost the keyboard, stopped taking text, or closed |
| 12 | `IM_KEY` | serial, context, code, pressed (0, 1, 2 for a repeat), character, modifiers: a key for that window; answer with `IM_KEY_DONE` |
| 13 | `IM_CURSOR` | context, x, y, width, height: the window's text cursor, in screen pixels |
| 14 | `IM_SURROUNDING` | context, text, cursor, anchor: the text around the window's cursor (offsets in bytes); not for terminals |
| 15 | `IM_STATUS` | current, sources: as the request, to the clients with a menu bar window in the input method's user's session, when it changes and when a menu bar appears; both empty when the input method goes |
| 16 | `IM_SELECT` | id: to the input method, a menu bar's `IM_SELECT` |
| 17 | `SHORTCUT` | id (`SHORTCUT_LAUNCHPAD` 1, `SHORTCUT_LOCK` 2): a desktop shortcut was pressed, to the clients with a menu bar window |

The error codes are:

- `INVALID_OBJECT` (1)
- `INVALID_REQUEST` (2)
- `INVALID_BUFFER` (3)

### Buffer

| Kind | Opcode | Message |
|---|---|---|
| Request | 0 | `DESTROY` |
| Event | 0 | `RELEASE` |

`RELEASE` means the server has copied the buffer, so the client may draw into it again.

### Window

**Requests**

| Opcode | Request | Arguments |
|---|---|---|
| 0 | `DESTROY` | |
| 1 | `ATTACH` | buffer id (0 detaches) |
| 2 | `DAMAGE` | x, y, width, height, in buffer pixels |
| 3 | `FRAME` | new callback id |
| 4 | `COMMIT` | |
| 5 | `SET_TITLE` | title |
| 6 | `SET_ROLE` | role: normal 0, menu bar 1, Dock 2, greeter 3 (root only), menu 4. Only before the window is first shown. |
| 7 | `SET_APP_ID` | app id: the program, for docks (both client libraries send the program's name) |
| 8 | `SET_CURSOR` | shape over the content: arrow 0, text 1, hand 2, none 3 |
| 9 | `MINIMIZE` | |
| 10 | `SET_SCALE` | pixels per point the buffers are drawn at, 1 to 4 (1 at first) |
| 11 | `MOVE` | x, y on the screen, in pixels: places a menu, lens, notification or candidate window (roles 4, 5, 6 and 7) |
| 12 | `SET_MENUS` | the program's menus for the menu bar: one item per line, "menu title TAB item label TAB item id", and optionally TAB and the item's keys as the menu shows them ("Ctrl+N"); the label "-" is a separator. The program handles the keys itself |
| 13 | `SET_ANCHOR` | parent window id, rel_x, rel_y (pixels relative to parent content origin): anchors a menu (role 4 only), flipping/clamping away from screen edges and bars |
| 14 | `SET_STYLE` | flags, before the window is first shown. Full-size content 1: the content fills the whole frame, title bar included; the server draws only the close, minimize, and zoom buttons over its top strip, and no title. Configure sizes are then the frame's size. |
| 15 | `SET_DRAG_REGIONS` | count (at most 16), then x, y, width, height of each, in buffer pixels: where a press moves the window and a double click zooms it, for full-size content. With none (the default) it is the strip as high as a title bar along the top; presses elsewhere go to the program. |
| 16 | `TEXT_INPUT` | on (1) or off (0), purpose: normal 0, terminal 1, password 2. While on and the window has the keyboard, its keys go to the input method first (never for a password). See "Input methods" |
| 17 | `TEXT_CURSOR` | x, y, width, height of the text cursor, in buffer pixels of the content: the input method puts its candidates there |
| 18 | `TEXT_SURROUNDING` | text, cursor, anchor: the text around the cursor, offsets in bytes |

Attach, damage, and frame requests take effect together at the next `COMMIT`.

**Roles.** The menu bar and the Dock are the desktop shell's windows. They have no frame, sit above all normal windows, and take pointer input but never the keyboard. The server places them: the menu bar at the top left (it should be as wide as the screen), the Dock centred on the bottom edge. New, moved, and zoomed normal windows stay in the free area between them. Bars usually use `ARGB8888` buffers to look translucent. The greeter role (`ROLE_GREETER = 3`, root only) covers the login, lock, and user-switcher screen and receives the keyboard when `active_uid == -1`.

**Events**

| Opcode | Event | Arguments |
|---|---|---|
| 0 | `CONFIGURE` | width, height |
| 1 | `CLOSE` | |
| 2 | `FOCUS` | 1 or 0 |
| 3 | `POINTER_ENTER` | x, y |
| 4 | `POINTER_LEAVE` | |
| 5 | `POINTER_MOTION` | x, y |
| 6 | `POINTER_BUTTON` | button, pressed, x, y |
| 7 | `SCROLL` | dx, dy |
| 8 | `KEY` | code, pressed, character, modifiers |
| 9 | `MENU` | item id: the user chose this item of `SET_MENUS` |
| 10 | `DRAG_ENTER` | x, y, actions offered, preferred action, item count, mimes (one per line) |
| 11 | `DRAG_MOTION` | x, y, preferred action |
| 12 | `DRAG_LEAVE` | |
| 13 | `DRAG_DROP` | x, y, action, mime, length, plus a sealed memfd with the data when length > 0 and a read-only file descriptor or nothing |
| 14 | `DRAG_ENDED` | accepted, action: to the source window, when its drag is over |
| 15 | `PREEDIT` | text, cursor begin, cursor end: the input method's text being composed, to draw at the cursor, underlined, without changing the text (empty: none) |
| 16 | `COMMIT_TEXT` | text: insert it at the cursor, in place of the preedit |
| 17 | `DELETE_SURROUNDING` | before, after: delete that many bytes around the cursor |

- `CONFIGURE` is the size the user dragged the window to. The client answers by committing a buffer of that size.
- `CLOSE` asks the client to close the window. The client decides what to do.
- Pointer coordinates are relative to the top-left corner of the window's content.
- Buttons are evdev codes: `BTN_LEFT` is `0x110`, `BTN_RIGHT` is `0x111`, and `BTN_MIDDLE` is `0x112`.
- In `KEY`:
  - `code` is the evdev key code.
  - `pressed` is 0 for a release, 1 for a press, and 2 for a repeat while the key is held. The server makes the repeats.
  - `character` is the Unicode character from the keymap, or 0.
  - `modifiers` is a bit mask: Shift 1, Ctrl 2, Alt 4, Caps Lock 8.

### Callback

| Kind | Opcode | Message |
|---|---|---|
| Event | 0 | `DONE`, with the time in milliseconds, followed by `DELETE_ID`. For a frame callback it also carries the frame period and the time until the server's next frame, both in microseconds (see "How a frame works") |
| Event | 0 | `CLIPBOARD_DATA`, for a `GET_CLIPBOARD` callback: length, plus one descriptor (a sealed memfd holding the text) when length > 0, followed by `DELETE_ID` |

## Drag and drop

A drag carries data in one or more MIME types from a source window to a target window. The server
draws the drag icon and decides where the pointer is; the two programs never talk to each other.

**Actions.** Copy is 1 and move is 2. The source offers a mask of them. While the drag moves, the
preferred action is copy if Alt is held and move otherwise (copy when only copy is offered).

**The source.**
- It sends `START_DRAG` while the left button that was pressed in the window is still held,
  usually once the pointer has moved 4 to 6 points from the press. Otherwise the server ignores it.
- The icon is a premultiplied ARGB image at most 256 pixels on a side, in a sealed memfd. The hot
  spot is the point of the icon under the pointer. Without an icon the server draws a page.
- `DRAG_SET_DATA` follows, once per MIME type, in the order of `START_DRAG`'s list. Each message
  carries up to 1 MiB of data in a sealed memfd. For `text/uri-list` it may also carry a read-only
  descriptor of the first file, so that sandboxed targets can read it without opening paths.
- From `START_DRAG` until `DRAG_ENDED` the window gets no pointer events.
- `DRAG_ENDED` tells whether the target accepted the drop and with which action. After an accepted
  move the source removes the original, or, for files, shows that they are gone.

**The target.**
- `DRAG_ENTER` comes when the pointer enters a window during a drag. `DRAG_MOTION` follows as it
  moves, and `DRAG_LEAVE` when it leaves. Coordinates are in buffer pixels of the content, like
  pointer events.
- The target answers `DRAG_ENTER` and every `DRAG_MOTION` with `DRAG_ACCEPT`: the action it would
  take there and the MIME type it wants, or action 0 where it would refuse. The server shows a
  green plus on the icon when the target accepts a copy.
- On release over a target that accepts, the target gets `DRAG_DROP` with the data in the MIME type
  it chose. It answers with `DRAG_FINISH` once it has used the data. Without that answer the drag
  ends as refused after 5 seconds.
- On release elsewhere, on a target that refuses, or on Escape, the icon flies back to where the
  drag started and fades, and the source gets `DRAG_ENDED` with accepted 0.

**Types the desktop uses.**
- `text/uri-list`: `file://` URIs, one per line, percent-encoded. vfiles offers these for files.
- `text/plain;charset=utf-8`: text, and file paths for programs that take text only.

In vLang, `display.Drag(actions).offer(mime, data).with_icon(pixels, w, h, hot_x, hot_y)` builds a
drag and `Connection.start_drag(win, drag)` starts it. `uri_list(paths)` and `uri_list_paths(list)`
convert between paths and `text/uri-list`. In C, use `vd_start_drag`, `vd_drag_accept` and
`vd_drag_finish`, and the `VD_DRAG_*` events.

## How a frame works

1. The client draws into its memfd.
2. It sends `ATTACH`, `DAMAGE`, `FRAME`, and `COMMIT`.
3. On `COMMIT`, the server copies the damaged rectangles into its own copy of the window and sends `RELEASE`. The client can therefore reuse one buffer, waiting only for `RELEASE` and not for the screen. `display.vl` keeps a second buffer, made the first time it presents while the first is still held, and fills whichever is free with what changed since that buffer was last filled, so `present()` does not wait for the server at all. The first commit maps the window: the server places new windows in a cascade from (48, 40).
4. The server renders at most about 60 times a second, from a one-shot `timerfd`:
   1. It composites only the damaged parts of the screen into a back buffer: wallpaper, then windows from bottom to top with their decorations.
   2. It copies those parts to the mapped framebuffer.
   3. It sends the rectangle around them to the display with `VOSFB_FLUSH`, without waiting (`FBIOPAN_DISPLAY`, which sends the whole screen, on kernels without it).
5. After the frame is on screen, the server sends `DONE` for each `FRAME` callback. Windows that are not shown get `DONE` right away.

The server is the only frame clock. Its frames keep to a grid of 1/60 s, so they do not drift later by the timer's lateness, and after a pause the next frame comes at once and starts a new grid. `DONE` says when the next frame is due. An animating client draws as soon as `DONE` arrives, with its animations at their value at that time, so that what it commits is shown in the next frame at the time it was drawn for. In `display.vl`, `Window.animation_time()` gives that time and `Window.frame_wait_ms()` how long to wait before drawing; `FrameClock` wraps both for a client's own loop, and Visor's animations use it through `App.on_frame()`.

## Frame trace

To measure smoothness, the server can log each frame. A root client starts the log with `TRACE 1` and stops it with `TRACE 0 path`, which writes the log to `path`. `vdisplay --trace PATH` logs from the start and rewrites `PATH` every 5 seconds. The log keeps the last 120000 lines. It is text, one record per line, with fields separated by one space. Times are in microseconds of `CLOCK_MONOTONIC`.

- `M key value`: metadata at the top: `width`, `height`, `scale`, `gpu` (0 or 1), `period_us`.
- `F frame start compose copy flush composed_px sent_px commits`: a frame was presented. `start` is absolute; `compose`, `copy` and `flush` are how long each took. On the GPU path, compose is the CPU part (the scene and the top layer) and flush is the GPU compositor's frame: submitting it, waiting for it and flushing it to the screen. `composed_px` is the number of pixels composed, `sent_px` the number of pixels flushed to the device, and `commits` the number of client commits the frame contains.
- `I seq time kind pid`: input was delivered to a client: `kind` is `key`, `button`, `motion`, `scroll` or `resize`, and `pid` is the receiving process. Input the server answers itself has `pid` 0 and `kind` `drag` (moving a window, or a drag and drop), and the next frame answers it.
- `C frame pid window px`: a commit that goes into `frame`, with its damaged pixels.
- `A frame allocs frees`: heap allocations and frees on vdisplay's thread from the end of the previous traced frame to this one (vLang `std.alloc_counters()`, turned on when tracing starts). Not written for the first frame.
- `K seq submit done px`: a flush or 3D fence the device completed (from `VOSFB_FLUSH_TIMES`): when it was submitted and done, and the pixels flushed.
- `R seq frame`: the first frame that contains a commit made by that client after input `seq`, if that commit came within 200 ms (input that changes nothing on screen gets no `R`). The latency from input to screen is that frame's `start` plus `compose`, `copy` and `flush`, minus the input's `time`.

A client started with `VD_STATS=1` in its environment prints its own counts to stderr every 2 seconds while it commits: commits, kilopixels sent, frame callbacks, input events, the average and longest time from input to the next commit, and (vLang clients) heap allocations per commit on the drawing thread. From C, use `vd_trace(conn, mode, path)`; from vLang, `conn.trace(mode, path)`.

## Menus and frosted glass

A window with the menu role is a pop-up menu. It goes over everything, where `MOVE` puts it (kept on the screen), and never takes the keyboard. While menus are open, a press outside them, or Escape, sends `CLOSE` to each of them and goes no further.

Watchers (`WATCH_WINDOWS`) get `TOPLEVEL_MENUS` (event 6: handle, menus) after `TOPLEVEL` for windows that set menus. `vshell` shows the focused window's menus after its name on the menu bar, opens them as menu windows, and sends `MENU_ACTION` for the item chosen. `vterm` has Shell (New Window) and Edit (Copy, Paste) menus.

The menu bar, the Dock, and menus with translucent buffers are frosted: the server blurs what is behind them before laying them over it. It works out the blur at a quarter of the resolution (an eighth at scale 2) with three box blurs each way, and enlarges it bilinearly. A frosted window is drawn again whole whenever anything behind it changes.

## Notifications

A client sends `NOTIFY` (display request 19: app name, title, body) to show a notification; the server cuts the name to 64 bytes, the title to 200 and the body to 2000, at UTF-8 boundaries, and passes it on as `NOTIFICATION` (display event 9, with the sender's uid and pid first) to the clients with a menu bar window in the sender's session. Root's notifications, and those of a user whose session has no menu bar, go to the shown session's. From vLang, `conn.notify(app, title, body)`; from the shell, `vnotify [--app NAME] TITLE [BODY]`.

`vshell` shows each as a banner at the top right, under the menu bar: a window with `ROLE_NOTIFICATION = 6`, which goes over the normal windows and lenses but under menus and the greeter, is placed with `MOVE` (it may stand out past the right edge, so it can slide in), is frosted like a menu with 14-point corners, and never takes the keyboard. A banner slides in from the right, stays 5 seconds (while the pointer is over it, until two seconds after it leaves), and slides out; a click dismisses it. Up to three show at once, newest at the bottom; a fourth sends the oldest away, and the rest move up. Under Reduce Motion they appear and go without sliding.

`ROLE_LAUNCHPAD = 8` covers the whole screen for the Launchpad (`vlaunchpad`, in `/Applications/Launchpad.app`): the server places it at the top left, over the normal windows and the menu bar but under the Dock, lenses, banners, menus and the greeter, frosts what is behind it (never clearer than frosted, as it carries text), and gives it the keyboard when it is shown. The program makes it as large as the screen and closes it when it loses the keyboard.

`ROLE_LENS = 5` is a draggable, borderless floating panel that uses the same Liquid Glass material pipeline as the Dock. Left-button drags move it smoothly across the desktop, right-button presses are delivered to the client (for context menus), transparent corner pixels pass clicks through, and it takes keyboard focus when clicked so `Esc` or `q` can close it.

## Input methods

An input method turns keys into text a keyboard cannot type directly: pinyin into Chinese, romaji
into kana and kanji, jamo into Hangul. It is a client like any other that sends `IM_BIND`; it then
serves the windows of its own user (root's serves root's). A second bind for the same user replaces
the first. The input method of vOS is fcitx5, with a frontend of its own for this protocol; `imdemo`
is a small one for tests.

- **Taking text.** A window that takes text sends `TEXT_INPUT` with on and a purpose, and keeps
  `TEXT_CURSOR` up to date (and `TEXT_SURROUNDING` where it can). Visor's text fields, `vedit` and
  `vterm` do this. A password field sends purpose 2: its keys never reach an input method.
- **Activation.** When such a window has the keyboard, its user's input method gets `IM_ACTIVATE`
  with the window's handle as the context, then `IM_SURROUNDING` and `IM_CURSOR` (in screen pixels,
  again whenever the cursor or the window moves). When it loses the keyboard, stops taking text or
  closes, the input method gets `IM_DEACTIVATE`, and the window an empty `PREEDIT`.
- **Keys.** Each key for the window, presses, repeats and releases alike, goes to the input method
  as `IM_KEY` with a serial, after the server's own shortcuts (Alt+Tab, Alt+F4, Escape for menus).
  The input method answers `IM_KEY_DONE`: handled keys stop there, others go on to the window as
  `KEY`. Keys keep their order: while one waits for its answer, the keys after it wait too. A key
  not answered in 300 ms goes to the window as not handled, and so do the waiting keys of an input
  method that disconnects. The 300 ms count from when the key before it was answered, as the input
  method takes keys one at a time. Only the input method that was sent a key can answer it.
- **Text.** `IM_PREEDIT`, `IM_COMMIT` and `IM_DELETE_SURROUNDING` reach the window named by the
  context as `PREEDIT`, `COMMIT_TEXT` and `DELETE_SURROUNDING`, only while it is the active
  context of that input method; text is cut to 1000 bytes. The window draws the preedit at its
  cursor, underlined, and replaces it with the next commit.
- **Candidates.** The input method shows them in its own window with `ROLE_CANDIDATE = 7`: no
  frame, over everything including menus, placed with `MOVE` (kept on the screen), frosted like a
  menu, and never given the keyboard or focus.
- **Input sources.** The input method reports its sources and the current one with `IM_STATUS`;
  vshell shows the current one's label left of the clock, with a menu of the others, and switches
  with `IM_SELECT`. See [input-methods.md](input-methods.md).

From vLang, a window calls `set_text_input(on, purpose)`, `set_text_cursor(x, y, w, h)` and
`set_text_surrounding(text, cursor, anchor)`, and gets `Event.Preedit`, `Event.CommitText` and
`Event.DeleteSurrounding`; an input method calls `conn.im_bind()`, gets `Event.ImActivate`,
`ImDeactivate`, `ImKey`, `ImCursor` and `ImSurrounding`, and answers with `im_key_done`,
`im_preedit`, `im_commit` and `im_delete_surrounding`. A Visor view takes text by returning a
purpose from `text_purpose()` and implementing `text_cursor()`, `preedit()`, `commit_text()` and
`delete_surrounding()`.

## HiDPI

The server draws its decorations, shadows, and the cursor at a scale: screen pixels per point. It is 2 on screens of at least 2560x1600 pixels (`make run-gui` on a Mac starts at 2880x1800), 1 otherwise, or what `vdisplay --scale N` says. Clients learn it from `WELCOME` and `SCREEN`.

A window's buffers are drawn at scale 1 unless the client says otherwise with `SET_SCALE`. The server enlarges a buffer drawn below the screen's scale, each pixel becoming a square of screen pixels. Programs that know nothing of scales, such as SDL programs, thus keep their size in points. For such a window, `CONFIGURE` sizes and pointer positions are in its buffer pixels.

A client that sends `SET_SCALE` with the screen's scale draws pixel for pixel, and all its sizes and positions are screen pixels. `vterm`, `vshell`, and `vclock` do this: they open fonts at size times the scale, and draw with `paint.Canvas`, whose `scale` multiplies positions given in points.

## Input

The server reads every evdev device:

- Keys go to the focused window, translated by the keymap.
- The server takes the desktop's shortcuts first, as [shortcuts.md](shortcuts.md) lists them.
- Absolute tablet coordinates are scaled through `EVIOCGABS`, and relative mice move the pointer too.
- The cursor is the GPU's hardware cursor (`VOSFB_CURSOR_IMAGE`, `VOSFB_CURSOR_MOVE`).
- A button press grabs the pointer for its window until the release.

When the host resizes the display, `/dev/fb0` reports `POLLPRI`. The server then reads `VOSFB_DISPLAY_SIZE`, switches with `FBIOPUT_VSCREENINFO`, and redraws.

### Keymap files

Each line of a keymap file is `code normal shifted`:

- `code` is the evdev key code.
- `normal` and `shifted` are each a character, or `U+XXXX`.
- `#` starts a comment.

Translation rules:

- Caps Lock swaps the case of letters.
- Ctrl with a letter gives the control character.

## Sessions

`vsession` runs as root alongside `vdisplay` and listens on `/run/vos-session` (`SOCK_SEQPACKET`, mode `0666`). It uses the same 8-byte header and little-endian argument framing as `/run/vos-display` (object id `1`). Every peer is identified via `SO_PEERCRED`.

### Requests (client -> `vsession`)

| Opcode | Request | Arguments | Caller |
|---|---|---|---|
| 0 | `LIST_USERS` | | any (replies with `USER` events + `USERS_DONE`) |
| 1 | `AUTHENTICATE` | name, password | root / greeter only (`AUTH_OK` or `AUTH_FAILED`) |
| 2 | `LOCK` | | active session user or root |
| 3 | `LOG_OUT` | | active session user or root |
| 4 | `SWITCH_USER` | | active session user or root |
| 5 | `RESTART` | | active session user or root / greeter |
| 6 | `SHUT_DOWN` | | active session user or root / greeter |
| 7 | `GREETER_HELLO` | | root only (registers greeter; replies `SHOW_LOGIN` or `SHOW_LOCK`) |
| 8 | `CHANGE_PASSWORD` | old, new | logged-in user (replies `OP_OK` or `SESSION_ERROR`) |
| 9 | `ADD_USER` | name, full_name, password | root only (replies `OP_OK` or `SESSION_ERROR`) |
| 10 | `KILL_APP` | pid | active session user (own non-protected PIDs) or root (replies `OP_OK` or `SESSION_ERROR`) |
| 11 | `DELETE_USER` | name, remove_home (optional i32) | root only; rejects uid < 1000, ends active session, updates `/etc/{passwd,shadow,group}`, removes pictures, clears matching `autologin=` (replies `OP_OK` or `SESSION_ERROR`) |
| 12 | `SET_FULL_NAME` | name, full_name | self or root; updates GECOS field in `/etc/passwd` atomically (replies `OP_OK` or `SESSION_ERROR`) |
| 13 | `SET_USER_PICTURE` | name, src_path | self or root; `""` clears, otherwise copies a readable PNG (≤ 4 MiB) or `.vicon` (≤ 256 KiB) to `/var/lib/vos/users/<name>.{png,vicon}` (mode `0644`) (replies `OP_OK` or `SESSION_ERROR`) |
| 14 | `SET_ADMIN` | is_admin (i32 0/1), name, password (optional for root) | root, or a `wheel` member authenticating with their own password; updates `wheel` group membership (`doas.conf` checks `:wheel`) and refuses to remove the last administrator (replies `OP_OK` or `SESSION_ERROR`) |

If `autologin=<name>` is set in `/etc/vos/desktop.conf` (and `--autologin` is not passed), `vsession` starts that user's session directly at boot and falls back to `vgreeter` if the user does not exist. `vgreeter` loads `/var/lib/vos/users/<name>.png` first, then `<name>.vicon`, then a built-in picture from `/usr/share/vos/pictures/`.

### Events (`vsession` -> client)

| Opcode | Event | Arguments |
|---|---|---|
| 0 | `USER` | uid, logged_in (0/1), name, full_name (GECOS) |
| 1 | `AUTH_OK` | uid |
| 2 | `AUTH_FAILED` | message |
| 3 | `SHOW_LOGIN` | |
| 4 | `SHOW_LOCK` | uid, name |
| 5 | `USERS_DONE` | |
| 6 | `SESSION_ERROR` | code, message |
| 7 | `OP_OK` | uid, message |

### The window server's side

`vdisplay` makes `/run/vos-display` mode `0666` and learns each client's uid with `SO_PEERCRED` when it connects. Until the first `SET_ACTIVE_SESSION` every window is shown, as before sessions existed (a desktop started without `vsession`). After it, each uid's windows form a desk of their own, and greeter windows (role 3, root only) one more:

- Only the active desk is on the screen and gets the pointer and keyboard. `SET_ACTIVE_SESSION(-1)` shows the greeters' desk, and the greeter window has the keyboard.
- A client sees only its own user's windows: `WATCH_WINDOWS`, `TOPLEVEL`, `ACTIVATE`, and `MENU_ACTION` leave out other users' windows. Each user has a clipboard of their own.
- Windows of a desk that is not shown keep running; their frame callbacks come at a tenth of the rate.
- `END_SESSION(uid)` disconnects the user's clients. For root it leaves out the client that asked (`vsession`) and clients with a greeter window.
- `MEMORY_PRESSURE` (display request `17`, root only: `level`, `avail_kb`, `total_kb`, `top_pid`, `top_rss_kb`, `top_comm`): sent by `vsession` when `/proc/vos/mempressure` reports low (`1`) or critical (`2`) pressure (edge-triggered with a 10 s cooldown while critical). `vdisplay` passes it to the menu bar as `MEMORY_LOW`; `vshell` shows an alert naming the program and offers to close it, which sends `KILL_APP` (`10`) to `/run/vos-session` as the user (so only their own programs close), or ends it itself where no `vsession` runs. `wsdemo --memory-low PID:NAME` sends a test notice.

Each desk shows its user's wallpaper: the `wallpaper` key of `~/.config/vos/desktop.conf` over `/etc/vos/desktop.conf` (a P6 PPM or BMP, scaled to cover the screen; the painted gradient if it cannot be read). The login screen and a desktop without sessions use the system's. The `scale` key (`auto`, `1`, or `2`) of the system's file sets the screen's scale unless `--scale` does. `vshell` reads the Dock's items from the file the `dock` key names.

`vgreeter` is the greeter: it lists the users (`LIST_USERS`), takes a password, and sends `AUTHENTICATE`. On `SHOW_LOCK` it shows only the locked user. Left and Right pick a user, Enter logs in, Escape clears the password. Its Restart and Shut Down buttons send `RESTART` and `SHUT_DOWN`. The vOS menu in `vshell` sends `LOCK`, `SWITCH_USER`, `LOG_OUT`, `RESTART`, and `SHUT_DOWN`.

## Client libraries

### vLang

```vl
import display;

let conn, err = display.connect();
let win, werr = conn.create_window(320, 200, "hello");
win.pixels()[0] = 0x336699;
win.damage_rect(0, 0, 320, 200);
win.present();                  // Attach, damage, frame, and commit
let events, eerr = conn.events(16);   // Waits up to 16 ms: Configure, Close, Key, Frame, ...
conn.set_clipboard("copied text");
conn.request_clipboard();       // The text comes back as a Clipboard event
```

The vLang client creates a shared buffer on the first `present()` after a resize.
Handle allocation errors there. The client can keep two buffers in flight and
one outstanding frame callback per window. If both buffers are busy, the next
release submits the accumulated damage. A call without explicit damage covers
the entire canvas.

For expensive drawing, keep a dirty flag across event batches and draw once
when `win.ready_to_draw()` is true. A busy connection can return several batches
in succession. Match each input event to its window ID, since an earlier event in
the same batch may have closed a popup. `win.destroy()` cancels its pending frame
callback. `conn.close()` releases the remaining windows and their shared mappings.

### C

```c
vd_connection *c = vd_connect();
vd_window *w = vd_create_window(c, 320, 200, "hello");
vd_pixels(w)[0] = 0x336699;
vd_damage(w, 0, 0, 320, 200);
vd_present(w);
vd_event ev;
while (vd_next_event(c, &ev, 16) > 0) { /* ev.type is VD_KEY, VD_CONFIGURE, ... */ }
```

`vd_fd()` returns the socket for `poll`. `vd_busy()` is true while the server still holds the last
presented frame; programs that draw as fast as they can (SDL's `vosdisplay` driver does this)
wait for it to clear through `vd_next_event()`. The C library has no clipboard calls yet.

### Text

Clients draw text themselves; the protocol carries none. Both libraries share one text engine,
`user/lib/vd_text.c`, which decodes UTF-8, keeps a glyph cache per font, and blends glyph
coverage into a canvas. Characters a font lacks are drawn as `?`. A font draws into any canvas of
0x00RRGGBB pixels; `(x, y)` is the top of the first line, and `\n` starts a new line.

There are two kinds of font:

- **The built-in 8x8 bitmap font** (ASCII), at any integer scale.
- **TrueType and OpenType files**, rendered anti-aliased by FreeType 2.13.3 at any pixel size and shaped by HarfBuzz 10.2 (kerning, ligatures, marks).
  - The disk has DejaVu Sans, DejaVu Sans Mono, and their bold faces in `/usr/share/fonts/dejavu`, as `VD_FONT_SANS`, `VD_FONT_MONO`, and so on (`text.SANS`, `text.MONO` in vLang).
  - Their coverage includes Latin, Greek, Cyrillic, box drawing, and block elements.
  - **Fallback:** text is split into runs by the first face that has each character: the font itself, then fonts added with `vd_font_add_fallback` (`font.add_fallback(path)`), then Noto Sans CJK SC (`/usr/share/fonts/noto-cjk`, `text.CJK`: Chinese, Japanese kana, Korean Hangul) and DejaVu Sans. The fallback faces open only when text first needs a character the font lacks. Single characters (`vd_draw_glyph`, as vterm draws its cells) fall back the same way.
  - Programs that open font files also link `-lharfbuzz -lfreetype -lm`.

```c
vd_font *f = vd_font_open(VD_FONT_SANS, 16);   // Or vd_font_builtin(2)
vd_draw_text(vd_pixels(w), vd_width(w), vd_height(w), 10, 10, 0xffffff, f, "Hello");
int width = vd_text_width(f, "Hello"), line = vd_font_line_height(f);
```

```vl
import text;
let font = try text.open(text.SANS, 16);       // Or text.builtin(2)
font.draw(win.pixels(), win.width, win.height, 10, 10, u32(0xffffff), "Hello");
```

To link, run `cc prog.c -lvosdisplay -lharfbuzz -lfreetype -lm` on vOS, or `toolchain/vlang-vos prog.vl -o prog -lvosdisplay -lharfbuzz -lfreetype -lm` on the host.
