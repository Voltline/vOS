// present.c - swap chains: offscreen textures, a window of the window server (its canvas is
// the target, and vd_present shows it), or /dev/fb0 for the whole screen without a window server
#include "internal.h"
#include "vos_display.h"
#include "vos_fb.h"

#include <fcntl.h>
#include <linux/fb.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_BUFFERS 3

struct vitra_swapchain {
    vitra_device *dev;
    vitra_surface surface;
    vd_window *window;
    vitra_texture *tex[MAX_BUFFERS];   // OFFSCREEN and FRAMEBUFFER: owned; WINDOW: tex[0] wraps the canvas
    vitra_texture wrap;
    uint32_t count, current;
    bool acquired;
    int fb;                             // FRAMEBUFFER
    uint32_t *fb_mem;
    size_t fb_size;
    int fb_w, fb_h;
};

static vitra_result make_offscreen(vitra_swapchain *sc, int w, int h)
{
    for (uint32_t i = 0; i < sc->count; i++) {
        vitra_texture_destroy(sc->tex[i]);
        sc->tex[i] = NULL;
        vitra_texture_desc d = {sizeof(d), VITRA_FORMAT_BGRA8, w, h, 1, 1, VITRA_TEXTURE_TARGET | VITRA_TEXTURE_SAMPLED};
        vitra_result r = vitra_texture_create(sc->dev, &d, &sc->tex[i]);
        if (r != VITRA_OK) return r;
    }
    return VITRA_OK;
}

vitra_result vitra_swapchain_create(vitra_device *dev, const vitra_swapchain_desc *d, vitra_swapchain **out)
{
    if (!dev || !d || !out) return VITRA_ERROR_INVALID;
    *out = NULL;
    vitra_swapchain *sc = calloc(1, sizeof(*sc));
    if (!sc) return VITRA_ERROR_OUT_OF_MEMORY;
    sc->dev = dev;
    sc->surface = d->surface;
    sc->fb = -1;
    vitra_result r = VITRA_OK;
    if (d->surface == VITRA_SURFACE_OFFSCREEN) {
        sc->count = d->buffers ? (d->buffers > MAX_BUFFERS ? MAX_BUFFERS : d->buffers) : 2;
        r = d->width > 0 && d->height > 0 ? make_offscreen(sc, d->width, d->height) : VITRA_ERROR_INVALID;
    } else if (d->surface == VITRA_SURFACE_WINDOW) {
        if (!d->window) r = VITRA_ERROR_INVALID;
        sc->window = d->window;
        sc->count = 1;
    } else if (d->surface == VITRA_SURFACE_FRAMEBUFFER) {
        sc->fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
        struct fb_var_screeninfo var;
        if (sc->fb < 0 || ioctl(sc->fb, FBIOGET_VSCREENINFO, &var) != 0 || var.bits_per_pixel != 32) r = VITRA_ERROR_DEVICE_LOST;
        else {
            sc->fb_w = (int)var.xres;
            sc->fb_h = (int)var.yres;
            sc->fb_size = (size_t)sc->fb_w * sc->fb_h * 4;
            void *m = mmap(NULL, sc->fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, sc->fb, 0);
            if (m == MAP_FAILED) r = VITRA_ERROR_DEVICE_LOST;
            else {
                sc->fb_mem = m;
                sc->count = 1;
                r = make_offscreen(sc, sc->fb_w, sc->fb_h);
            }
        }
    } else {
        r = VITRA_ERROR_INVALID;
    }
    if (r != VITRA_OK) {
        vt_warn(dev, "vitra_swapchain_create", "cannot open the surface (%s)", vitra_result_name(r));
        vitra_swapchain_destroy(sc);
        return r;
    }
    *out = sc;
    return VITRA_OK;
}

vitra_result vitra_swapchain_acquire(vitra_swapchain *sc, vitra_texture **target)
{
    if (!sc || !target) return VITRA_ERROR_INVALID;
    if (sc->surface == VITRA_SURFACE_WINDOW) {
        // The canvas moves when the window is resized, so wrap it afresh each frame
        uint32_t *px = vd_pixels(sc->window);
        if (!px) return VITRA_ERROR_DEVICE_LOST;
        vt_texture_wrap(&sc->wrap, sc->dev, VITRA_FORMAT_BGRA8, vd_width(sc->window), vd_height(sc->window), px);
        *target = &sc->wrap;
    } else {
        *target = sc->tex[sc->current];
    }
    sc->acquired = true;
    return VITRA_OK;
}

vitra_result vitra_swapchain_present(vitra_swapchain *sc)
{
    if (!sc || !sc->acquired) {
        vt_warn(sc ? sc->dev : NULL, "vitra_swapchain_present", "present without acquire");
        return VITRA_ERROR_INVALID;
    }
    sc->acquired = false;
    if (sc->surface == VITRA_SURFACE_WINDOW) {
        return vd_present(sc->window) == 0 ? VITRA_OK : VITRA_ERROR_DEVICE_LOST;
    }
    if (sc->surface == VITRA_SURFACE_FRAMEBUFFER) {
        memcpy(sc->fb_mem, sc->tex[0]->data, sc->fb_size);
        struct vosfb_flush f = {0, 0, (uint32_t)sc->fb_w, (uint32_t)sc->fb_h, 0, 0, 0};
        if (ioctl(sc->fb, VOSFB_FLUSH, &f) != 0) {
            struct fb_var_screeninfo var;
            if (ioctl(sc->fb, FBIOGET_VSCREENINFO, &var) == 0) ioctl(sc->fb, FBIOPAN_DISPLAY, &var);
        }
        return VITRA_OK;
    }
    sc->current = (sc->current + 1) % sc->count;
    return VITRA_OK;
}

vitra_result vitra_swapchain_resize(vitra_swapchain *sc, int width, int height)
{
    if (!sc) return VITRA_ERROR_INVALID;
    if (sc->surface == VITRA_SURFACE_OFFSCREEN) return width > 0 && height > 0 ? make_offscreen(sc, width, height) : VITRA_ERROR_INVALID;
    return VITRA_OK;    // a window's canvas is wrapped at each acquire; the framebuffer keeps its size
}

void vitra_swapchain_destroy(vitra_swapchain *sc)
{
    if (!sc) return;
    for (uint32_t i = 0; i < MAX_BUFFERS; i++) vitra_texture_destroy(sc->tex[i]);
    if (sc->fb_mem) munmap(sc->fb_mem, sc->fb_size);
    if (sc->fb >= 0) close(sc->fb);
    free(sc);
}
