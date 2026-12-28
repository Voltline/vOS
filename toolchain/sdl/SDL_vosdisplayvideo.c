/*
  FILE: toolchain/sdl/SDL_vosdisplayvideo.c
  SDL2 video driver for the vOS window server (vdisplay), through its C client library
  (libvosdisplay, user/include/vos_display.h). Each SDL window is a window on the server, so SDL
  programs run beside the terminal and other clients; input comes from the server's events.
  build_sdl.sh copies it to src/video/vosdisplay/ in the SDL source tree.

  SDL picks this driver when a window server is running, and falls back to vosfb (the whole
  framebuffer) otherwise. SDL_VIDEODRIVER=vosfb or =vosdisplay chooses one.

  The window surface is the window's canvas: SDL draws into it and SDL_UpdateWindowSurface()
  damages and presents it, then waits (up to 100 ms) until the server has taken the frame. That
  paces programs that draw as fast as they can to the server's frame rate, as vsync would.

  Licensed like SDL itself (zlib).
*/
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_VOSDISPLAY

#include <errno.h>
#include <time.h>
#include <vos_display.h>

#include "SDL_video.h"
#include "SDL_mouse.h"
#include "SDL_timer.h"
#include "../SDL_sysvideo.h"
#include "../../events/SDL_events_c.h"
#include "../../events/SDL_keyboard_c.h"
#include "../../events/SDL_mouse_c.h"
#include "../../events/SDL_scancode_tables_c.h"

#define VOSDISPLAY_DRIVER_NAME "vosdisplay"

typedef struct
{
    vd_connection *conn;
    int width, height; /* of the screen */
    int cursor_hidden; /* SDL_ShowCursor(SDL_DISABLE) */
} VOSDISPLAY_Data;

/* The server draws the pointer; SDL may only show or hide it. Every cursor is the arrow. */
static SDL_Cursor *VOSDISPLAY_CreateDefaultCursor(void)
{
    return (SDL_Cursor *)SDL_calloc(1, sizeof(SDL_Cursor));
}

static SDL_Cursor *VOSDISPLAY_CreateSystemCursor(SDL_SystemCursor id)
{
    (void)id;
    return VOSDISPLAY_CreateDefaultCursor();
}

static void VOSDISPLAY_FreeCursor(SDL_Cursor *cursor)
{
    SDL_free(cursor);
}

static int VOSDISPLAY_ShowCursor(SDL_Cursor *cursor)
{
    SDL_VideoDevice *dev = SDL_GetVideoDevice();
    VOSDISPLAY_Data *data;
    SDL_Window *window;

    if (!dev || !dev->driverdata) {
        return 0;
    }
    data = (VOSDISPLAY_Data *)dev->driverdata;
    data->cursor_hidden = cursor == NULL;
    for (window = dev->windows; window; window = window->next) {
        if (window->driverdata) {
            vd_set_cursor((vd_window *)window->driverdata, data->cursor_hidden ? VD_CURSOR_NONE : VD_CURSOR_ARROW);
        }
    }
    return 0;
}

static int VOSDISPLAY_Available(void)
{
    vd_connection *c = vd_connect();
    if (!c) {
        return 0;
    }
    vd_disconnect(c);
    return 1;
}

static int VOSDISPLAY_VideoInit(_THIS)
{
    VOSDISPLAY_Data *data = (VOSDISPLAY_Data *)_this->driverdata;
    SDL_DisplayMode mode;

    data->conn = vd_connect();
    if (!data->conn) {
        return SDL_SetError("vosdisplay: cannot connect to the window server: %s", strerror(errno));
    }
    vd_screen_size(data->conn, &data->width, &data->height);

    SDL_zero(mode);
    mode.format = SDL_PIXELFORMAT_RGB888; /* XRGB8888, the server's only format */
    mode.w = data->width;
    mode.h = data->height;
    mode.refresh_rate = 60;
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        return -1;
    }
    SDL_AddDisplayMode(&_this->displays[0], &mode);

    {
        SDL_Mouse *mouse = SDL_GetMouse();
        mouse->CreateSystemCursor = VOSDISPLAY_CreateSystemCursor;
        mouse->ShowCursor = VOSDISPLAY_ShowCursor;
        mouse->FreeCursor = VOSDISPLAY_FreeCursor;
        SDL_SetDefaultCursor(VOSDISPLAY_CreateDefaultCursor());
    }
    return 0;
}

static void VOSDISPLAY_VideoQuit(_THIS)
{
    VOSDISPLAY_Data *data = (VOSDISPLAY_Data *)_this->driverdata;
    if (data->conn) {
        vd_disconnect(data->conn);
        data->conn = NULL;
    }
}

static int VOSDISPLAY_GetDisplayBounds(_THIS, SDL_VideoDisplay *display, SDL_Rect *rect)
{
    VOSDISPLAY_Data *data = (VOSDISPLAY_Data *)_this->driverdata;
    rect->x = 0;
    rect->y = 0;
    rect->w = data->width;
    rect->h = data->height;
    return 0;
}

static int VOSDISPLAY_CreateWindow(_THIS, SDL_Window *window)
{
    VOSDISPLAY_Data *data = (VOSDISPLAY_Data *)_this->driverdata;
    vd_window *w;
    int width = window->w, height = window->h;

    if (window->flags & SDL_WINDOW_FULLSCREEN) {
        /* No fullscreen on a window server: a window as large as the screen */
        width = data->width;
        height = data->height;
        window->w = width;
        window->h = height;
    }
    w = vd_create_window(data->conn, width, height, window->title ? window->title : "SDL");
    if (!w) {
        return SDL_SetError("vosdisplay: cannot create a window: %s", strerror(errno));
    }
    window->driverdata = w;
    if (data->cursor_hidden) {
        vd_set_cursor(w, VD_CURSOR_NONE);
    }
    /* The server places windows itself and does not say where */
    return 0;
}

static void VOSDISPLAY_DestroyWindow(_THIS, SDL_Window *window)
{
    if (window->driverdata) {
        vd_destroy_window((vd_window *)window->driverdata);
        window->driverdata = NULL;
    }
}

static void VOSDISPLAY_SetWindowTitle(_THIS, SDL_Window *window)
{
    if (window->driverdata) {
        vd_set_title((vd_window *)window->driverdata, window->title ? window->title : "");
    }
}

static void VOSDISPLAY_SetWindowSize(_THIS, SDL_Window *window)
{
    vd_window *w = (vd_window *)window->driverdata;
    if (w && (vd_width(w) != window->w || vd_height(w) != window->h)) {
        vd_resize(w, window->w, window->h);
    }
}

static void VOSDISPLAY_SetWindowFullscreen(_THIS, SDL_Window *window, SDL_VideoDisplay *display,
                                           SDL_bool fullscreen)
{
    VOSDISPLAY_Data *data = (VOSDISPLAY_Data *)_this->driverdata;
    if (fullscreen) {
        SDL_SendWindowEvent(window, SDL_WINDOWEVENT_RESIZED, data->width, data->height);
    } else {
        SDL_SendWindowEvent(window, SDL_WINDOWEVENT_RESIZED, window->windowed.w, window->windowed.h);
    }
}

static int VOSDISPLAY_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format, void **pixels,
                                              int *pitch)
{
    vd_window *w = (vd_window *)window->driverdata;
    int width, height;

    if (!w) {
        return SDL_SetError("vosdisplay: the window is gone");
    }
    SDL_GetWindowSizeInPixels(window, &width, &height);
    if ((vd_width(w) != width || vd_height(w) != height) && vd_resize(w, width, height) < 0) {
        return SDL_SetError("vosdisplay: cannot resize the window: %s", strerror(errno));
    }
    *format = SDL_PIXELFORMAT_RGB888;
    *pixels = vd_pixels(w);
    *pitch = vd_width(w) * 4;
    return 0;
}

static void VOSDISPLAY_HandleEvent(_THIS, const vd_event *e);

static int64_t VOSDISPLAY_NowNs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int VOSDISPLAY_UpdateWindowFramebuffer(_THIS, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    VOSDISPLAY_Data *data = (VOSDISPLAY_Data *)_this->driverdata;
    vd_window *w = (vd_window *)window->driverdata;
    int64_t busy_deadline_ns, target_ns, now;
    int got_frame = 0;
    vd_event ev;
    int i;

    if (!w) {
        return SDL_SetError("vosdisplay: the window is gone");
    }
    for (i = 0; i < numrects; i++) {
        vd_damage(w, rects[i].x, rects[i].y, rects[i].w, rects[i].h);
    }
    if (vd_present(w) < 0) {
        return SDL_SetError("vosdisplay: present failed: %s", strerror(errno));
    }
    /* Pace to the server's frame clock (DONE) while waiting for the buffer to be released.
       Handling events may destroy the window, so look it up again each time. */
    now = VOSDISPLAY_NowNs();
    busy_deadline_ns = now + 100000000LL;
    target_ns = vd_next_frame_ns(data->conn);
    if (target_ns > now + 50000000LL) {
        target_ns = now + 50000000LL;
    }
    while (window->driverdata == w) {
        int busy = vd_busy(w);
        int64_t cur = VOSDISPLAY_NowNs();
        int64_t deadline = busy ? busy_deadline_ns : target_ns;
        int left;
        if (!busy && (got_frame || cur >= target_ns)) {
            break;
        }
        left = (int)((deadline - cur + 999999LL) / 1000000LL);
        if (left <= 0 || vd_next_event(data->conn, &ev, left) <= 0) {
            break;
        }
        if (ev.type == VD_FRAME && ev.window == w) {
            got_frame = 1;
            continue;
        }
        VOSDISPLAY_HandleEvent(_this, &ev);
    }
    return 0;
}

static void VOSDISPLAY_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    /* The canvas belongs to the window */
}

static SDL_Window *VOSDISPLAY_FindWindow(_THIS, vd_window *w)
{
    SDL_Window *window;
    for (window = _this->windows; window; window = window->next) {
        if (window->driverdata == w) {
            return window;
        }
    }
    return NULL;
}

static Uint8 VOSDISPLAY_Button(int button)
{
    switch (button) {
    case VD_BTN_LEFT:
        return SDL_BUTTON_LEFT;
    case VD_BTN_MIDDLE:
        return SDL_BUTTON_MIDDLE;
    case VD_BTN_RIGHT:
        return SDL_BUTTON_RIGHT;
    default:
        return 0;
    }
}

/* A Unicode character as UTF-8, for SDL_TEXTINPUT */
static void VOSDISPLAY_EncodeUTF8(int c, char out[5])
{
    if (c < 0x80) {
        out[0] = (char)c;
        out[1] = 0;
    } else if (c < 0x800) {
        out[0] = (char)(0xc0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3f));
        out[2] = 0;
    } else if (c < 0x10000) {
        out[0] = (char)(0xe0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        out[2] = (char)(0x80 | (c & 0x3f));
        out[3] = 0;
    } else {
        out[0] = (char)(0xf0 | (c >> 18));
        out[1] = (char)(0x80 | ((c >> 12) & 0x3f));
        out[2] = (char)(0x80 | ((c >> 6) & 0x3f));
        out[3] = (char)(0x80 | (c & 0x3f));
        out[4] = 0;
    }
}

static void VOSDISPLAY_HandleEvent(_THIS, const vd_event *e)
{
    vd_event ev = *e;
    SDL_Window *window = VOSDISPLAY_FindWindow(_this, ev.window);
    if (!window) {
        return;
    }
    {
        switch (ev.type) {
        case VD_CONFIGURE:
            /* The user dragged the resize grip. A window SDL may not resize keeps its size. */
            if (window->flags & SDL_WINDOW_RESIZABLE) {
                SDL_SendWindowEvent(window, SDL_WINDOWEVENT_RESIZED, ev.width, ev.height);
            } else {
                vd_resize((vd_window *)window->driverdata, window->w, window->h);
                SDL_SendWindowEvent(window, SDL_WINDOWEVENT_EXPOSED, 0, 0);
            }
            break;
        case VD_CLOSE:
            SDL_SendWindowEvent(window, SDL_WINDOWEVENT_CLOSE, 0, 0);
            break;
        case VD_FOCUS:
            SDL_SetKeyboardFocus(ev.focused ? window : NULL);
            break;
        case VD_POINTER_ENTER:
            SDL_SetMouseFocus(window);
            SDL_SendMouseMotion(window, 0, 0, ev.x, ev.y);
            break;
        case VD_POINTER_LEAVE:
            SDL_SetMouseFocus(NULL);
            break;
        case VD_POINTER_MOTION:
            SDL_SendMouseMotion(window, 0, 0, ev.x, ev.y);
            break;
        case VD_POINTER_BUTTON: {
            Uint8 button = VOSDISPLAY_Button(ev.button);
            if (button) {
                SDL_SendMouseMotion(window, 0, 0, ev.x, ev.y);
                SDL_SendMouseButton(window, 0, ev.pressed ? SDL_PRESSED : SDL_RELEASED, button);
            }
            break;
        }
        case VD_SCROLL:
            /* The server's positive dy is down; SDL's positive y is away from the user */
            SDL_SendMouseWheel(window, 0, (float)ev.dx, (float)-ev.dy, SDL_MOUSEWHEEL_NORMAL);
            break;
        case VD_KEY: {
            SDL_Scancode sc = SDL_GetScancodeFromTable(SDL_SCANCODE_TABLE_LINUX, ev.code);
            if (sc != SDL_SCANCODE_UNKNOWN) {
                SDL_SendKeyboardKey(ev.pressed ? SDL_PRESSED : SDL_RELEASED, sc);
            }
            /* Printable characters as text, unless Ctrl or Alt makes the key a shortcut */
            if (ev.pressed && ev.ch >= 32 && ev.ch != 127 && !(ev.mods & (VD_MOD_CTRL | VD_MOD_ALT))) {
                char text[5];
                VOSDISPLAY_EncodeUTF8(ev.ch, text);
                SDL_SendKeyboardText(text);
            }
            break;
        }
        default:
            break;
        }
    }
}

static void VOSDISPLAY_PumpEvents(_THIS)
{
    VOSDISPLAY_Data *data = (VOSDISPLAY_Data *)_this->driverdata;
    vd_event ev;

    while (data->conn && vd_next_event(data->conn, &ev, 0) > 0) {
        VOSDISPLAY_HandleEvent(_this, &ev);
    }
}

static void VOSDISPLAY_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device->driverdata);
    SDL_free(device);
}

static SDL_VideoDevice *VOSDISPLAY_CreateDevice(void)
{
    SDL_VideoDevice *device;

    if (!VOSDISPLAY_Available()) {
        return NULL;
    }
    device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        SDL_OutOfMemory();
        return NULL;
    }
    device->driverdata = SDL_calloc(1, sizeof(VOSDISPLAY_Data));
    if (!device->driverdata) {
        SDL_free(device);
        SDL_OutOfMemory();
        return NULL;
    }
    device->VideoInit = VOSDISPLAY_VideoInit;
    device->VideoQuit = VOSDISPLAY_VideoQuit;
    device->GetDisplayBounds = VOSDISPLAY_GetDisplayBounds;
    device->GetDisplayUsableBounds = VOSDISPLAY_GetDisplayBounds;
    device->PumpEvents = VOSDISPLAY_PumpEvents;
    device->CreateSDLWindow = VOSDISPLAY_CreateWindow;
    device->DestroyWindow = VOSDISPLAY_DestroyWindow;
    device->SetWindowTitle = VOSDISPLAY_SetWindowTitle;
    device->SetWindowSize = VOSDISPLAY_SetWindowSize;
    device->SetWindowFullscreen = VOSDISPLAY_SetWindowFullscreen;
    device->CreateWindowFramebuffer = VOSDISPLAY_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = VOSDISPLAY_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = VOSDISPLAY_DestroyWindowFramebuffer;
    device->free = VOSDISPLAY_DeleteDevice;
    return device;
}

VideoBootStrap VOSDISPLAY_bootstrap = {
    VOSDISPLAY_DRIVER_NAME, "vOS window server (vdisplay)",
    VOSDISPLAY_CreateDevice,
    NULL /* No message boxes */
};

#endif /* SDL_VIDEO_DRIVER_VOSDISPLAY */
