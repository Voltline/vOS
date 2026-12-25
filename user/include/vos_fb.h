// FILE: user/include/vos_fb.h
// vOS additions to the Linux fbdev interface of /dev/fb0 (VirtIO-GPU)

#pragma once

#include <stdint.h>

#define VOSFB_CURSOR_SIZE 64

// Hardware cursor image, 64x64 pixels of 0xAARRGGBB, and its hot spot
#define VOSFB_CURSOR_IMAGE 0x5610UL
struct vosfb_cursor_image {
    uint32_t hot_x, hot_y;
    uint32_t pixels[VOSFB_CURSOR_SIZE * VOSFB_CURSOR_SIZE];
};

// Move, show, or hide the hardware cursor
#define VOSFB_CURSOR_MOVE 0x5611UL
struct vosfb_cursor_pos {
    int32_t x, y;
    uint32_t visible;
};

// The size the host display asks for (uint32_t[2]). poll() reports POLLPRI on /dev/fb0 when it
// changes; FBIOPUT_VSCREENINFO switches the framebuffer to it.
#define VOSFB_DISPLAY_SIZE 0x5612UL

// Transfer and flush only a damaged rectangle, and report host completion.
#define VOSFB_FLUSH 0x5613UL
#define VOSFB_FLUSH_ASYNC 1U
struct vosfb_flush {
    uint32_t x, y, w, h;    // Clipped to the framebuffer; w==0 || h==0 flushes the full screen
    uint32_t flags;         // 0 = wait for completion; VOSFB_FLUSH_ASYNC = queue only
    uint32_t seq;           // Out: sequence number assigned to this flush
    uint32_t completed_seq; // Out: latest flush sequence completed by the host
};
