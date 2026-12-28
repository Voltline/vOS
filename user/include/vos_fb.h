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

// Modes the display device can switch to via FBIOPUT_VSCREENINFO.
#define VOSFB_GET_MODES      0x5614UL
#define VOSFB_MAX_MODES      16U
#define VOSFB_MODE_PREFERRED (1U << 0) // Host display's native/requested size
#define VOSFB_MODE_CURRENT   (1U << 1) // Active framebuffer mode

struct vosfb_mode {
    uint32_t width;
    uint32_t height;
    uint32_t flags; // VOSFB_MODE_*
};

struct vosfb_modes {
    uint32_t count;                           // Out: number of valid entries in modes[]
    uint32_t reserved;                        // Out: 0
    struct vosfb_mode modes[VOSFB_MAX_MODES]; // Out: deduplicated modes, preferred first
};

// Device flush and 3D fence completion timestamps (CLOCK_MONOTONIC nanoseconds).
#define VOSFB_FLUSH_TIMES       0x5615UL
#define VOSFB_MAX_FLUSH_TIMES   64U
#define VOSFB_FLUSH_TIME_3D     (1U << 0)

struct vosfb_flush_time {
    uint32_t seq;        // 2D flush seq or 3D flush/fence seq
    uint32_t pixels;     // Flushed pixel count (w * h; 0 for non-flush 3D fence)
    uint64_t submit_ns;  // CLOCK_MONOTONIC ns when submitted to virtio-gpu ctrlq
    uint64_t done_ns;    // CLOCK_MONOTONIC ns when host completed it
    uint32_t flags;      // 0 = 2D flush, VOSFB_FLUSH_TIME_3D = 3D flush/fence
    uint32_t reserved;   // 0
};

struct vosfb_flush_times {
    uint32_t count;      // Out: number of valid entries (0..VOSFB_MAX_FLUSH_TIMES)
    uint32_t dropped;    // Out: entries overwritten since last call
    struct vosfb_flush_time entries[VOSFB_MAX_FLUSH_TIMES];
};

// Double-buffered scanout page flip between buffer 0 and buffer 1 in /dev/fb0.
#define VOSFB_FLIP        0x5616UL
#define VOSFB_FLIP_ASYNC  (1U << 0)
#define VOSFB_FLIP_QUERY  (1U << 1)

struct vosfb_flip {
    uint32_t buffer;        // In: target buffer 0 or 1; Out: active buffer
    uint32_t x, y, w, h;    // In: damaged rect (w==0 || h==0 => full frame)
    uint32_t flags;         // In: VOSFB_FLIP_*
    uint32_t seq;           // Out: assigned sequence number
    uint32_t completed_seq; // Out: latest completed seq
    uint32_t buf_stride;    // Out: byte offset of buffer 1 in /dev/fb0 mmap (page-aligned)
};
