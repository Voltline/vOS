// FILE: user/include/vos_gpu.h
// User-kernel ABI for /dev/vosgpu (VirtIO-GPU 3D / Virgl).
#ifndef VOS_GPU_H
#define VOS_GPU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VOSGPU_GET_CAPS           0x5620UL
#define VOSGPU_RES_CREATE         0x5621UL
#define VOSGPU_RES_DESTROY        0x5622UL
#define VOSGPU_TRANSFER_TO_HOST   0x5623UL
#define VOSGPU_TRANSFER_FROM_HOST 0x5624UL
#define VOSGPU_SUBMIT_3D          0x5625UL
#define VOSGPU_WAIT_FENCE         0x5626UL
// Shows a 3D resource (bind SCANOUT) on the screen instead of /dev/fb0; res_id 0 gives it back.
// The framebuffer also comes back when the resource or the descriptor goes away.
#define VOSGPU_SET_SCANOUT        0x5627UL
// Sends a rectangle of the resource on the screen to the display
#define VOSGPU_FLUSH              0x5628UL

#define VOSGPU_CAP_BLOB           (1U << 0)
#define VOSGPU_CAP_CTX_INIT       (1U << 1)
#define VOSGPU_CAP_ASYNC_SUBMIT   (1U << 2)
#define VOSGPU_RES_FLAG_BLOB      (1U << 0)
#define VOSGPU_SUBMIT_ASYNC       (1U << 0)

struct vosgpu_caps {
    uint32_t has_virgl;
    uint32_t virgl_version;
    uint32_t num_capsets;
    uint32_t max_capset_size;
    uint32_t features;
};

struct vosgpu_res_create {
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint64_t backing_size;
    // Out:
    uint32_t res_id;
    uint32_t pad;
    uint64_t mmap_offset;
    uint64_t mapped_size;
};

struct vosgpu_transfer {
    uint32_t res_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
    uint64_t offset;
};

struct vosgpu_submit {
    uint64_t cmd_ptr;
    uint32_t size_bytes;
    uint32_t flags;
    uint64_t fence_out;
};

// SET_SCANOUT: res_id and its size in w, h. FLUSH: res_id and the rectangle.
struct vosgpu_rect {
    uint32_t res_id;
    uint32_t x, y, w, h;
};

#ifdef __cplusplus
}
#endif

#endif // VOS_GPU_H
