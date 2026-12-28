# `/dev/fb0` Framebuffer Interface (VirtIO-GPU 2D)

`/dev/fb0` exposes the VirtIO-GPU 2D scanout framebuffer as a 32 bpp `B8G8R8X8` linear buffer
(`0x00RRGGBB` as a little-endian `uint32_t`). Backing memory is sized to the active mode and
reallocated on mode changes.

- Maximum supported resolution: `3840 × 2400` (`FB_MAX_W = 3840`, `FB_MAX_H = 2400`).
- Pixel format: `bits_per_pixel = 32`, `red = {16, 8, 0}`, `green = {8, 8, 0}`,
  `blue = {0, 8, 0}`, `transp = {24, 0, 0}`.
- Shared header: `user/include/vos_fb.h`.

## Standard Linux fbdev ioctls

| ioctl | Value | Notes |
| --- | --- | --- |
| `FBIOGET_VSCREENINFO` | `0x4600UL` | Reports active `xres`, `yres`, 32 bpp `B8G8R8X8` layout. |
| `FBIOPUT_VSCREENINFO` | `0x4601UL` | Switches mode if `xres`/`yres` changed and `bits_per_pixel == 32` (`0 < xres <= 3840`, `0 < yres <= 2400`). Returns `-EINVAL` if out of bounds, `-ENOMEM` if backing allocation fails. |
| `FBIOGET_FSCREENINFO` | `0x4602UL` | `id = "virtio-gpu"`, `smem_len = xres * yres * 4`, `line_length = xres * 4`, `visual = 2`. |
| `FBIOPAN_DISPLAY` | `0x4606UL` | Full-screen transfer and synchronous flush. |
| `FBIO_WAITFORVSYNC` | `0x40044620UL` | Full-screen transfer and synchronous flush. |
| `FBIOBLANK` | `0x4611UL` | No-op returning `0`. |

## vOS Extensions (`user/include/vos_fb.h`)

### `VOSFB_CURSOR_IMAGE` (`0x5610UL`)

Uploads a `64 × 64` ARGB (`0xAARRGGBB`) hardware cursor image and hot spot:

```c
#define VOSFB_CURSOR_SIZE 64
struct vosfb_cursor_image {
    uint32_t hot_x, hot_y;
    uint32_t pixels[VOSFB_CURSOR_SIZE * VOSFB_CURSOR_SIZE];
};
```

### `VOSFB_CURSOR_MOVE` (`0x5611UL`)

Moves, shows, or hides the hardware cursor. `x, y` is where the image's top left corner goes (the pointer's position minus the hot spot), as Linux guests send it; it may be negative near the top and left edges. QEMU's cocoa display places the image there and does not apply the hot spot itself.

```c
struct vosfb_cursor_pos {
    int32_t x, y;
    uint32_t visible;
};
```

### `VOSFB_DISPLAY_SIZE` (`0x5612UL`)

Returns `uint32_t size[2] = {width, height}` for the size requested by the host display. When the
host resizes the display, `poll()` on `/dev/fb0` reports `POLLPRI`; calling `VOSFB_DISPLAY_SIZE`
re-queries the host (clamped to `3840 × 2400`) and clears the pending flag.

### `VOSFB_FLUSH` (`0x5613UL`)

Transfers and flushes a damaged rectangle (clipped to the framebuffer; `w == 0 || h == 0` flushes
the full screen). Passing `VOSFB_FLUSH_ASYNC` queues the flush without waiting for host completion.

```c
#define VOSFB_FLUSH_ASYNC 1U
struct vosfb_flush {
    uint32_t x, y, w, h;
    uint32_t flags;
    uint32_t seq;
    uint32_t completed_seq;
};
```

### `VOSFB_GET_MODES` (`0x5614UL`)

Enumerates the modes that `virtio-gpu` can switch to via `FBIOPUT_VSCREENINFO`. Does not clear
`POLLPRI` / `display_changed`.

```c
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
    uint32_t count;                           // Number of valid entries in modes[]
    uint32_t reserved;                        // Always 0
    struct vosfb_mode modes[VOSFB_MAX_MODES]; // Deduplicated, preferred first
};
```

Ordering and contents:
- `modes[0]` is always the host's preferred/requested mode (`VOSFB_MODE_PREFERRED`).
- Remaining entries are deduplicated standard modes within `3840 × 2400` (`800×600`, `1024×768`,
  `1280×720`, `1280×800`, `1440×900`, `1600×900`, `1680×1050`, `1920×1080`, `1920×1200`,
  `2560×1440`, `2560×1600`, `2880×1800`, `3840×2160`) plus the active mode if non-standard, sorted
  ascending by `(width, height)`.
- Exactly one entry carries `VOSFB_MODE_CURRENT` (matching `FBIOGET_VSCREENINFO`). If the active
  mode is also the preferred mode, `modes[0]` carries both flags.

## Mode Switch Sequence

Because `FBIOPUT_VSCREENINFO` reallocates the backing framebuffer pages, clients with an active
`mmap()` must:

1. `munmap()` the old framebuffer mapping.
2. Call `FBIOPUT_VSCREENINFO` with the target `xres`, `yres`, `xres_virtual = xres`,
   `yres_virtual = yres`, and `bits_per_pixel = 32`.
3. Call `FBIOGET_FSCREENINFO` to fetch the new `line_length` and `smem_len`.
4. `mmap()` the new framebuffer using the updated `smem_len`.
5. Redraw and flush.

### `VOSFB_FLUSH_TIMES` (`0x5615UL`)

Drains the ring of recent device flush and 3D fence completion timestamps (up to 64 entries since
the previous call). Used by `vdisplay` to record `K` lines in frame traces.

```c
#define VOSFB_FLUSH_TIMES     0x5615UL
#define VOSFB_MAX_FLUSH_TIMES 64U
#define VOSFB_FLUSH_TIME_3D   (1U << 0)

struct vosfb_flush_time {
    uint32_t seq;        // 2D flush seq or 3D flush/fence seq
    uint32_t pixels;     // Flushed pixel count (w * h; 0 for non-flush 3D fence)
    uint64_t submit_ns;  // CLOCK_MONOTONIC ns when submitted to virtio-gpu ctrlq
    uint64_t done_ns;    // CLOCK_MONOTONIC ns when host completed it
    uint32_t flags;      // 0 = 2D flush, VOSFB_FLUSH_TIME_3D = 3D flush/fence
    uint32_t reserved;   // Always 0
};

struct vosfb_flush_times {
    uint32_t count;      // Valid entries in entries[] (0..VOSFB_MAX_FLUSH_TIMES)
    uint32_t dropped;    // Entries overwritten since the previous call
    struct vosfb_flush_time entries[VOSFB_MAX_FLUSH_TIMES];
};
```

Each call returns the oldest-to-newest entries accumulated since the last drain and resets the
ring (`count = 0`, `dropped = 0`). When more than 64 completions occur between drains, the oldest
entries are overwritten and `dropped` counts them.

### `VOSFB_FLIP` (`0x5616UL`)

Double-buffered scanout page flip between buffer `0` (`FB_RESOURCE`) and buffer `1`
(`FB_RESOURCE_BACK`). `/dev/fb0` exposes `yres_virtual = 2 * yres` and `smem_len = 2 * buf_stride`
where `buf_stride = align_up(xres * yres * 4, PAGE_SIZE)`.

```c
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
```

Pass `VOSFB_FLIP_QUERY` to inspect the active buffer and `buf_stride` without flipping. When
flipping to the inactive buffer, the driver transfers the damaged rectangle (or the full frame on
first flip), switches scanout 0 to the target resource via `SET_SCANOUT`, flushes it, and records
the timing in `VOSFB_FLUSH_TIMES`.
