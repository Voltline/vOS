/*
  FILE: toolchain/sdl/SDL_vosfbvideo.c
  SDL2 video driver for vOS: windows draw into /dev/fb0 and input comes from /dev/input/event*
  through SDL's evdev layer. build_sdl.sh copies it to src/video/vosfb/ in the SDL source tree.

  Every window sits at the top-left corner of the screen (one display, no window manager), so a
  window is usually created full screen. Window surfaces are shadow buffers that the driver copies
  to the framebuffer on SDL_UpdateWindowSurface(), followed by FBIOPAN_DISPLAY, which pushes the
  frame to the host and waits for it.

  Licensed like SDL itself (zlib).
*/
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_VOSFB

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "SDL_video.h"
#include "SDL_mouse.h"
#include "../SDL_sysvideo.h"
#include "../SDL_pixels_c.h"
#include "../../events/SDL_events_c.h"
#include "../../core/linux/SDL_evdev.h"

#define VOSFB_DRIVER_NAME "vosfb"

typedef struct
{
    int fd;
    Uint8 *screen; /* Mapped framebuffer */
    size_t screen_len;
    int width, height, pitch;
} VOSFB_Data;

static VOSFB_Data fb = { -1, NULL, 0, 0, 0, 0 };

static int VOSFB_Available(void)
{
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    close(fd);
    return 1;
}

static int VOSFB_VideoInit(_THIS)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    SDL_DisplayMode mode;

    fb.fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb.fd < 0) {
        return SDL_SetError("vosfb: cannot open /dev/fb0: %s", strerror(errno));
    }
    if (ioctl(fb.fd, FBIOGET_VSCREENINFO, &var) < 0 || ioctl(fb.fd, FBIOGET_FSCREENINFO, &fix) < 0) {
        close(fb.fd);
        return SDL_SetError("vosfb: FBIOGET_*SCREENINFO failed");
    }
    if (var.bits_per_pixel != 32) {
        close(fb.fd);
        return SDL_SetError("vosfb: %u bits per pixel is not supported", var.bits_per_pixel);
    }
    fb.width = (int)var.xres;
    fb.height = (int)var.yres;
    fb.pitch = (int)fix.line_length;
    fb.screen_len = (size_t)fix.line_length * var.yres;
    fb.screen = mmap(NULL, fb.screen_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb.fd, 0);
    if (fb.screen == MAP_FAILED) {
        fb.screen = NULL;
        close(fb.fd);
        return SDL_SetError("vosfb: cannot map /dev/fb0");
    }

    SDL_zero(mode);
    mode.format = SDL_PIXELFORMAT_RGB888; /* XRGB8888, as the framebuffer stores it */
    mode.w = fb.width;
    mode.h = fb.height;
    mode.refresh_rate = 30; /* How often the kernel pushes the framebuffer to the display */
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        return -1;
    }
    SDL_AddDisplayMode(&_this->displays[0], &mode);

    SDL_EVDEV_Init();
    return 0;
}

static void VOSFB_VideoQuit(_THIS)
{
    SDL_EVDEV_Quit();
    if (fb.screen) {
        munmap(fb.screen, fb.screen_len);
        fb.screen = NULL;
    }
    if (fb.fd >= 0) {
        close(fb.fd);
        fb.fd = -1;
    }
}

static int VOSFB_GetDisplayBounds(_THIS, SDL_VideoDisplay *display, SDL_Rect *rect)
{
    rect->x = 0;
    rect->y = 0;
    rect->w = fb.width;
    rect->h = fb.height;
    return 0;
}

static int VOSFB_CreateWindow(_THIS, SDL_Window *window)
{
    /* One screen without a window manager: windows sit at the origin and have focus. */
    window->x = 0;
    window->y = 0;
    SDL_SetMouseFocus(window);
    SDL_SetKeyboardFocus(window);
    return 0;
}

static void VOSFB_SetWindowPosition(_THIS, SDL_Window *window)
{
    window->x = 0;
    window->y = 0;
}

static void VOSFB_SetWindowFullscreen(_THIS, SDL_Window *window, SDL_VideoDisplay *display,
                                      SDL_bool fullscreen)
{
    if (fullscreen) {
        SDL_SendWindowEvent(window, SDL_WINDOWEVENT_RESIZED, fb.width, fb.height);
    }
}

static void VOSFB_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    SDL_Surface *surface = (SDL_Surface *)SDL_SetWindowData(window, "_SDL_VosfbSurface", NULL);
    SDL_FreeSurface(surface);
}

static int VOSFB_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format, void **pixels,
                                         int *pitch)
{
    SDL_Surface *surface;
    int w, h;

    VOSFB_DestroyWindowFramebuffer(_this, window);
    SDL_GetWindowSizeInPixels(window, &w, &h);
    surface = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_RGB888);
    if (!surface) {
        return -1;
    }
    SDL_SetWindowData(window, "_SDL_VosfbSurface", surface);
    *format = SDL_PIXELFORMAT_RGB888;
    *pixels = surface->pixels;
    *pitch = surface->pitch;
    return 0;
}

static int VOSFB_UpdateWindowFramebuffer(_THIS, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    SDL_Surface *surface = (SDL_Surface *)SDL_GetWindowData(window, "_SDL_VosfbSurface");
    SDL_Rect screen = { 0, 0, fb.width, fb.height };
    struct fb_var_screeninfo var;
    int i, y;

    if (!surface) {
        return SDL_SetError("vosfb: the window has no framebuffer");
    }
    for (i = 0; i < numrects; i++) {
        SDL_Rect r;
        if (!SDL_IntersectRect(&rects[i], &screen, &r)) {
            continue;
        }
        if (r.x + r.w > surface->w) {
            r.w = surface->w - r.x;
        }
        if (r.y + r.h > surface->h) {
            r.h = surface->h - r.y;
        }
        for (y = r.y; y < r.y + r.h; y++) {
            SDL_memcpy(fb.screen + (size_t)y * fb.pitch + (size_t)r.x * 4,
                       (Uint8 *)surface->pixels + (size_t)y * surface->pitch + (size_t)r.x * 4,
                       (size_t)r.w * 4);
        }
    }
    SDL_zero(var);
    ioctl(fb.fd, FBIOPAN_DISPLAY, &var);
    return 0;
}

static void VOSFB_PumpEvents(_THIS)
{
    SDL_EVDEV_Poll();
}

static void VOSFB_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device);
}

static SDL_VideoDevice *VOSFB_CreateDevice(void)
{
    SDL_VideoDevice *device;

    if (!VOSFB_Available()) {
        return NULL;
    }
    device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        SDL_OutOfMemory();
        return NULL;
    }
    device->VideoInit = VOSFB_VideoInit;
    device->VideoQuit = VOSFB_VideoQuit;
    device->GetDisplayBounds = VOSFB_GetDisplayBounds;
    device->GetDisplayUsableBounds = VOSFB_GetDisplayBounds;
    device->PumpEvents = VOSFB_PumpEvents;
    device->CreateSDLWindow = VOSFB_CreateWindow;
    device->SetWindowPosition = VOSFB_SetWindowPosition;
    device->SetWindowFullscreen = VOSFB_SetWindowFullscreen;
    device->CreateWindowFramebuffer = VOSFB_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = VOSFB_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = VOSFB_DestroyWindowFramebuffer;
    device->free = VOSFB_DeleteDevice;
    return device;
}

VideoBootStrap VOSFB_bootstrap = {
    VOSFB_DRIVER_NAME, "vOS framebuffer (/dev/fb0) and evdev input",
    VOSFB_CreateDevice,
    NULL /* No message boxes */
};

#endif /* SDL_VIDEO_DRIVER_VOSFB */
