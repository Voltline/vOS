// FILE: user/include/vos_display.h
// The C client library of the vOS window server (vdisplay). Link with -lvosdisplay.
// docs/display-protocol.md describes the protocol; user/display/display.vl is the vLang library.
//
//     vd_connection *c = vd_connect();
//     vd_window *w = vd_create_window(c, 320, 200, "Hello");
//     memset(vd_pixels(w), 0x40, 320 * 200 * 4);
//     vd_present(w);
//     vd_event ev;
//     while (vd_next_event(c, &ev, -1) > 0 && ev.type != VD_CLOSE) { }
//     vd_disconnect(c);

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct vd_connection vd_connection;
typedef struct vd_window vd_window;

enum vd_event_type {
    VD_CONFIGURE = 1,   // width, height: the user resized the window; call vd_resize
    VD_CLOSE,           // the close button or Alt+F4
    VD_FOCUS,           // focused
    VD_POINTER_ENTER,   // x, y
    VD_POINTER_LEAVE,
    VD_POINTER_MOTION,  // x, y
    VD_POINTER_BUTTON,  // button (VD_BTN_*), pressed, x, y
    VD_SCROLL,          // dx, dy in wheel steps, positive is right and down
    VD_KEY,             // code (evdev KEY_*), pressed (2: a repeat), ch (Unicode, 0 if none), mods (VD_MOD_*)
    VD_FRAME,           // time: the last vd_present() is on screen; a good moment to draw the next
    // Drag and drop: answer VD_DRAG_ENTER and each VD_DRAG_MOTION with vd_drag_accept(), and
    // VD_DRAG_DROP with vd_drag_finish(). Strings stay valid until the next vd_next_event().
    VD_DRAG_ENTER,      // x, y, actions offered, action preferred, count (items), text (mimes, one per line)
    VD_DRAG_MOTION,     // x, y, action
    VD_DRAG_LEAVE,
    VD_DRAG_DROP,       // x, y, action, mime, text (the data), length, file_fd (the first file or -1; yours to close)
    VD_DRAG_ENDED,      // to the source: accepted, action
    // Text input, after vd_set_text_input(w, 1, ...): the input method's text being composed
    // (draw it at the cursor, underlined; empty: none), text to insert, bytes to delete
    VD_PREEDIT,         // text, x = cursor begin, y = cursor end (bytes, -1 for none)
    VD_COMMIT_TEXT,     // text
    VD_DELETE_SURROUNDING,  // x = bytes before the cursor, y = bytes after
    // To an input method, after vd_im_bind(); window is NULL, context is a window's handle
    VD_IM_ACTIVATE,     // context, purpose (VD_TEXT_*), text (the app id)
    VD_IM_DEACTIVATE,   // context
    VD_IM_KEY,          // serial, context, code, pressed, ch, mods: answer with vd_im_key_done()
    VD_IM_CURSOR,       // context, x, y, width, height: the text cursor in screen pixels
    VD_IM_SURROUNDING,  // context, text, x = cursor, y = anchor (bytes)
    VD_IM_SELECT,       // text: the id of the input source the menu bar chose
};

// What a window's text is for (vd_set_text_input)
#define VD_TEXT_NORMAL   0
#define VD_TEXT_TERMINAL 1
#define VD_TEXT_PASSWORD 2

// Window roles (vd_set_role), before the window is first shown
#define VD_ROLE_NORMAL    0
#define VD_ROLE_MENU      4
#define VD_ROLE_CANDIDATE 7     // an input method's candidates, placed with vd_move()

#define VD_DND_COPY 1
#define VD_DND_MOVE 2

#define VD_BTN_LEFT   0x110
#define VD_BTN_RIGHT  0x111
#define VD_BTN_MIDDLE 0x112

#define VD_MOD_SHIFT 1
#define VD_MOD_CTRL  2
#define VD_MOD_ALT   4
#define VD_MOD_CAPS  8

typedef struct vd_event {
    int type;
    vd_window *window;
    int x, y;
    int width, height;
    int button, pressed;
    int code, ch, mods;
    int dx, dy;
    int focused;
    uint32_t time;
    uint32_t period_us, next_frame_us; // VD_FRAME: server frame period and time until next frame
    int action, actions, count, accepted;   // drag and drop
    const char *mime;
    const char *text;
    int length;
    int file_fd;
    int serial, context, purpose;   // input method events
} vd_event;

// Connects to $VOS_DISPLAY, else /run/vos-display for root, else /tmp/vos-display-<uid>.
// Returns NULL with errno set on failure.
vd_connection *vd_connect(void);
void vd_disconnect(vd_connection *c);
int vd_fd(vd_connection *c);                                // for poll(); then vd_next_event(c, &ev, 0)
void vd_screen_size(vd_connection *c, int *width, int *height);

vd_window *vd_create_window(vd_connection *c, int width, int height, const char *title);
void vd_destroy_window(vd_window *w);
int vd_set_title(vd_window *w, const char *title);
// The pointer's shape over the window's content
#define VD_CURSOR_ARROW 0
#define VD_CURSOR_TEXT  1
#define VD_CURSOR_HAND  2
#define VD_CURSOR_NONE  3
int vd_set_cursor(vd_window *w, int shape);
// Before the window is first shown: VD_STYLE_FULL_CONTENT makes the content fill the frame, with
// only the three title bar buttons drawn over it
#define VD_STYLE_FULL_CONTENT 1
int vd_set_style(vd_window *w, int flags);
// Where a press moves the window: `count` rectangles x, y, width, height in buffer pixels (with
// none, the strip as high as a title bar along the top)
int vd_set_drag_regions(vd_window *w, const int *rects, int count);
int vd_minimize(vd_window *w);

// Screen pixels per point (vd_set_scale draws a window's buffers at that many)
int vd_screen_scale(vd_connection *c);
int vd_set_scale(vd_window *w, int scale);
// Premultiplied ARGB buffers from now on (on), blended over what is behind
int vd_set_alpha(vd_window *w, int on);
int vd_set_role(vd_window *w, int role);
int vd_move(vd_window *w, int x, int y);    // menus and candidate windows, in screen pixels

// Text input (docs/display-protocol.md, "Input methods")
int vd_set_text_input(vd_window *w, int on, int purpose);
int vd_set_text_cursor(vd_window *w, int x, int y, int width, int height);  // buffer pixels
int vd_set_text_surrounding(vd_window *w, const char *text, int cursor, int anchor);

// Being the input method of the user's windows
int vd_im_bind(vd_connection *c);
int vd_im_key_done(vd_connection *c, int serial, int handled);
int vd_im_preedit(vd_connection *c, int context, const char *text, int cursor_begin, int cursor_end);
int vd_im_commit(vd_connection *c, int context, const char *text);
int vd_im_delete_surrounding(vd_connection *c, int context, int before, int after);
// The input sources for the menu bar: one per line, "id TAB label TAB name", and the current id
int vd_im_status(vd_connection *c, const char *current, const char *sources);

// Run the calling thread with real-time round-robin priority `priority` (1-99), as the window
// server does so that busy programs cannot delay its frames. Needs root; 0 on success.
int vd_realtime(int priority);
// The uid of the process at the other end of Unix socket fd, or -1
int vd_peer_uid(int fd);
int vd_peer_pid(int fd);                        // the process at the other end, 0 if unknown

// Frame tracing in the window server (root only): mode 1 starts (clearing the log), 0 stops and
// writes the log to `path`. The format is in docs/display-protocol.md, "Frame trace".
int vd_trace(vd_connection *c, int mode, const char *path);

// The canvas: width * height pixels of 0x00RRGGBB, row by row. vd_resize replaces it (cleared).
uint32_t *vd_pixels(vd_window *w);
int vd_width(vd_window *w);
int vd_height(vd_window *w);
int vd_resize(vd_window *w, int width, int height);

// Marks part of the canvas as changed; vd_present() with no damage sends the whole window.
void vd_damage(vd_window *w, int x, int y, int width, int height);
// Shows the canvas. A VD_FRAME event follows once it is on screen.
int vd_present(vd_window *w);

// True while the server still holds the last presented frame (a later vd_present() then waits
// for it). Programs that draw as fast as they can wait for it to clear, through vd_next_event().
int vd_busy(vd_window *w);
// Server frame clock (monotonic ns) updated from extended VD_FRAME (DONE) arguments.
// Before the first DONE, assumes 60 Hz (16666667 ns period).
int64_t vd_next_frame_ns(vd_connection *c);
int64_t vd_frame_period_ns(vd_connection *c);

// Drag and drop. vd_start_drag() is called while the left button pressed on w is held, once the
// pointer moved a few pixels: it offers n types (mimes[i] with data[i] of lengths[i] bytes) and
// the actions (VD_DND_*). file_fd: a read-only descriptor of the first file of text/uri-list, or
// -1; it stays the caller's. A VD_DRAG_ENDED event tells how the drag went.
int vd_start_drag(vd_window *w, int actions, int count, int n, const char *const *mimes,
                  const char *const *data, const int *lengths, int file_fd);
// A target's answer to VD_DRAG_ENTER and VD_DRAG_MOTION (action 0: it would refuse a drop)
int vd_drag_accept(vd_window *w, const char *mime, int action);
// A target is done with VD_DRAG_DROP
int vd_drag_finish(vd_window *w, int accepted);

// Waits up to timeout_ms (-1: forever) for an event: 1 with *ev filled in, 0 on timeout,
// -1 with errno set when the connection failed.
int vd_next_event(vd_connection *c, vd_event *ev, int timeout_ms);

// ===== Text =====
// Fonts draw UTF-8 text into any canvas of 0x00RRGGBB pixels, such as vd_pixels(). Each font
// keeps a cache of the glyphs it has drawn. Characters a font lacks are drawn as '?'.
typedef struct vd_font vd_font;

// The fonts on the disk (DejaVu, in /usr/share/fonts/dejavu)
#define VD_FONT_SANS      "/usr/share/fonts/dejavu/DejaVuSans.ttf"
#define VD_FONT_SANS_BOLD "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf"
#define VD_FONT_MONO      "/usr/share/fonts/dejavu/DejaVuSansMono.ttf"
#define VD_FONT_MONO_BOLD "/usr/share/fonts/dejavu/DejaVuSansMono-Bold.ttf"

// The built-in 8x8 bitmap font (ASCII), each pixel drawn as a scale x scale square.
vd_font *vd_font_builtin(int scale);
// A TrueType or OpenType font file, anti-aliased at pixel_size pixels per em, shaped with
// HarfBuzz. Characters the file lacks come from fallback fonts: those added with
// vd_font_add_fallback, then Noto Sans CJK SC and DejaVu Sans (opened at the first character
// that needs them). Programs that use it link with -lvosdisplay -lharfbuzz -lfreetype -lm.
// NULL with errno set on failure.
vd_font *vd_font_open(const char *path, int pixel_size);
// Adds a font file to try, before the default fallbacks, for characters the font lacks (at most
// four faces in all). 0 on success.
int vd_font_add_fallback(vd_font *f, const char *path);
void vd_font_close(vd_font *f);
// The distance between baselines, and the part of it above the baseline, in pixels
int vd_font_line_height(vd_font *f);
int vd_font_ascent(vd_font *f);
// The width of the widest line of utf8, in pixels
int vd_text_width(vd_font *f, const char *utf8);
// Draws utf8 with the top of its first line at (x, y), clipped to the canvas. '\n' starts a new
// line at x. Returns the x where the last line ends.
int vd_draw_text(uint32_t *pixels, int width, int height, int x, int y, uint32_t color,
                 vd_font *f, const char *utf8);

// Draws one character (a Unicode code point) with the top of its line at (x, y); returns x
// plus its advance.
int vd_draw_glyph(uint32_t *pixels, int width, int height, int x, int y, uint32_t color,
                  vd_font *f, uint32_t cp);

// ===== Pseudo-terminals =====
// Starts program with /bin/sh -c (NULL or "": the user's shell) on a new pseudo-terminal of
// rows x cols, with TERM=xterm-256color and the terminal as its controlling terminal. Returns
// the master's descriptor (non-blocking, close-on-exec) and the child's pid in *pid, or -1 with
// errno set.
int vd_pty_spawn(const char *program, int rows, int cols, int *pid);
// Tells the program on the terminal its new size (it gets SIGWINCH)
int vd_pty_resize(int master, int rows, int cols);

#ifdef __cplusplus
}
#endif
