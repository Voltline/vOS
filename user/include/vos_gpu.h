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

struct vosgpu_caps {
    uint32_t has_virgl;
    uint32_t virgl_version;
    uint32_t num_capsets;
    uint32_t max_capset_size;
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

#ifdef __cplusplus
}
#endif

#endif // VOS_GPU_H
