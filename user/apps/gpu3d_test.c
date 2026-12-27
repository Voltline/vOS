// FILE: user/apps/gpu3d_test.c
// Stage G1 smoke test for /dev/vosgpu (VirtIO-GPU 3D / Virgl).
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "vos_gpu.h"

#define VIRGL_CMD0(cmd, obj, len) ((uint32_t)(cmd) | ((uint32_t)(obj) << 8) | ((uint32_t)(len) << 16))
#define VIRGL_CCMD_CREATE_OBJECT        1U
#define VIRGL_CCMD_SET_FRAMEBUFFER_STATE 5U
#define VIRGL_CCMD_CLEAR                7U
#define VIRGL_OBJECT_SURFACE            8U
#define PIPE_TEXTURE_2D                 2U
#define PIPE_BIND_RENDER_TARGET         (1U << 1)
#define PIPE_BIND_SAMPLER_VIEW          (1U << 3)
#define VIRGL_FORMAT_B8G8R8A8_UNORM     1U
#define PIPE_CLEAR_COLOR0               (1U << 2)

static uint32_t f2u(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static int test_validation(int fd, uint32_t res_id, uint32_t w, uint32_t h)
{
    // Overflowing width*height*4 with backing_size == 0
    struct vosgpu_res_create rc = {0};
    rc.target = PIPE_TEXTURE_2D;
    rc.format = VIRGL_FORMAT_B8G8R8A8_UNORM;
    rc.width = 0x80000000U;
    rc.height = 0x80000000U;
    rc.depth = 1;
    if (ioctl(fd, VOSGPU_RES_CREATE, &rc) == 0 || errno != EINVAL) {
        printf("gpu3d_test: FAIL (res_create overflow expected EINVAL, got errno=%d)\n", errno);
        return 1;
    }

    // Excessive backing_size
    memset(&rc, 0, sizeof(rc));
    rc.target = PIPE_TEXTURE_2D;
    rc.format = VIRGL_FORMAT_B8G8R8A8_UNORM;
    rc.width = 16;
    rc.height = 16;
    rc.depth = 1;
    rc.backing_size = UINT64_MAX;
    if (ioctl(fd, VOSGPU_RES_CREATE, &rc) == 0 || errno != EINVAL) {
        printf("gpu3d_test: FAIL (res_create UINT64_MAX expected EINVAL, got errno=%d)\n", errno);
        return 1;
    }

    // Destroy resource ID 0
    uint32_t bad_id = 0;
    if (ioctl(fd, VOSGPU_RES_DESTROY, &bad_id) == 0 || errno != ENOENT) {
        printf("gpu3d_test: FAIL (destroy 0 expected ENOENT, got errno=%d)\n", errno);
        return 1;
    }

    // Out-of-bounds transfer box
    struct vosgpu_transfer tr = {0};
    tr.res_id = res_id;
    tr.x = w - 1;
    tr.y = 0;
    tr.w = 2;
    tr.h = 1;
    tr.d = 1;
    tr.stride = w * 4;
    if (ioctl(fd, VOSGPU_TRANSFER_TO_HOST, &tr) == 0 || errno != EINVAL) {
        printf("gpu3d_test: FAIL (oob box expected EINVAL, got errno=%d)\n", errno);
        return 1;
    }

    // Out-of-bounds mip level
    memset(&tr, 0, sizeof(tr));
    tr.res_id = res_id;
    tr.level = 1;
    tr.w = 1;
    tr.h = 1;
    tr.d = 1;
    if (ioctl(fd, VOSGPU_TRANSFER_TO_HOST, &tr) == 0 || errno != EINVAL) {
        printf("gpu3d_test: FAIL (oob level expected EINVAL, got errno=%d)\n", errno);
        return 1;
    }

    // Out-of-bounds offset
    memset(&tr, 0, sizeof(tr));
    tr.res_id = res_id;
    tr.w = 1;
    tr.h = 1;
    tr.d = 1;
    tr.offset = 1024 * 1024;
    if (ioctl(fd, VOSGPU_TRANSFER_TO_HOST, &tr) == 0 || errno != EINVAL) {
        printf("gpu3d_test: FAIL (oob offset expected EINVAL, got errno=%d)\n", errno);
        return 1;
    }
    (void)h;

    // NULL pointer for VOSGPU_WAIT_FENCE
    if (ioctl(fd, VOSGPU_WAIT_FENCE, NULL) == 0 || errno != EFAULT) {
        printf("gpu3d_test: FAIL (wait_fence NULL expected EFAULT, got errno=%d)\n", errno);
        return 1;
    }
    return 0;
}

int main(void)
{
    int fd = open("/dev/vosgpu", O_RDWR);
    if (fd < 0) {
        printf("gpu3d_test: open(/dev/vosgpu) failed: %s\n", strerror(errno));
        return 1;
    }

    struct vosgpu_caps caps = {0};
    if (ioctl(fd, VOSGPU_GET_CAPS, &caps) != 0) {
        printf("gpu3d_test: VOSGPU_GET_CAPS failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    printf("gpu3d_test: has_virgl=%u virgl_v=%u num_capsets=%u max_cap=%u\n",
           caps.has_virgl, caps.virgl_version, caps.num_capsets, caps.max_capset_size);
    if (!caps.has_virgl) {
        printf("gpu3d_test: FAIL (no virgl)\n");
        close(fd);
        return 1;
    }

    const uint32_t W = 64, H = 64;
    struct vosgpu_res_create rc = {0};
    rc.target = PIPE_TEXTURE_2D;
    rc.format = VIRGL_FORMAT_B8G8R8A8_UNORM;
    rc.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    rc.width = W;
    rc.height = H;
    rc.depth = 1;
    rc.array_size = 1;
    rc.last_level = 0;
    rc.nr_samples = 0;
    rc.backing_size = (uint64_t)W * H * 4;
    if (ioctl(fd, VOSGPU_RES_CREATE, &rc) != 0) {
        printf("gpu3d_test: VOSGPU_RES_CREATE failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    uint32_t *px = mmap(NULL, rc.mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)rc.mmap_offset);
    if (px == MAP_FAILED) {
        printf("gpu3d_test: mmap failed: %s\n", strerror(errno));
        ioctl(fd, VOSGPU_RES_DESTROY, &rc.res_id);
        close(fd);
        return 1;
    }
    memset(px, 0, rc.mapped_size);

    uint32_t cmd[32];
    int n = 0;
    // CREATE_SURFACE (handle 1 -> rc.res_id)
    cmd[n++] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, 5);
    cmd[n++] = 1;
    cmd[n++] = rc.res_id;
    cmd[n++] = VIRGL_FORMAT_B8G8R8A8_UNORM;
    cmd[n++] = 0; // first_element / level
    cmd[n++] = 0; // last_element / layers
    // SET_FRAMEBUFFER_STATE
    cmd[n++] = VIRGL_CMD0(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, 3);
    cmd[n++] = 1; // nr_cbufs
    cmd[n++] = 0; // zsurf handle
    cmd[n++] = 1; // cbuf0 handle
    // CLEAR (r=0.25, g=0.5, b=0.75, a=1.0)
    double depth = 1.0;
    uint32_t dwords[2];
    memcpy(dwords, &depth, 8);
    cmd[n++] = VIRGL_CMD0(VIRGL_CCMD_CLEAR, 0, 8);
    cmd[n++] = PIPE_CLEAR_COLOR0;
    cmd[n++] = f2u(0.25f);
    cmd[n++] = f2u(0.50f);
    cmd[n++] = f2u(0.75f);
    cmd[n++] = f2u(1.00f);
    cmd[n++] = dwords[0];
    cmd[n++] = dwords[1];
    cmd[n++] = 0;

    struct vosgpu_submit sub = {0};
    sub.cmd_ptr = (uint64_t)(uintptr_t)cmd;
    sub.size_bytes = (uint32_t)(n * 4);
    if (ioctl(fd, VOSGPU_SUBMIT_3D, &sub) != 0) {
        printf("gpu3d_test: VOSGPU_SUBMIT_3D failed: %s\n", strerror(errno));
        munmap(px, rc.mapped_size);
        ioctl(fd, VOSGPU_RES_DESTROY, &rc.res_id);
        close(fd);
        return 1;
    }

    struct vosgpu_transfer tr = {0};
    tr.res_id = rc.res_id;
    tr.level = 0;
    tr.stride = W * 4;
    tr.layer_stride = W * H * 4;
    tr.w = W;
    tr.h = H;
    tr.d = 1;
    if (ioctl(fd, VOSGPU_TRANSFER_FROM_HOST, &tr) != 0) {
        printf("gpu3d_test: VOSGPU_TRANSFER_FROM_HOST failed: %s\n", strerror(errno));
        munmap(px, rc.mapped_size);
        ioctl(fd, VOSGPU_RES_DESTROY, &rc.res_id);
        close(fd);
        return 1;
    }
    ioctl(fd, VOSGPU_WAIT_FENCE, &sub.fence_out);

    // BGRA8 little-endian: B=191, G=128, R=64, A=255
    int bad = 0;
    for (uint32_t i = 0; i < W * H; i++) {
        uint32_t p = px[i];
        int b = (int)(p & 0xff), g = (int)((p >> 8) & 0xff), r = (int)((p >> 16) & 0xff), a = (int)((p >> 24) & 0xff);
        if (abs(b - 191) > 1 || abs(g - 128) > 1 || abs(r - 64) > 1 || abs(a - 255) > 1) {
            if (bad < 4) {
                printf("gpu3d_test: pixel[%u] = BGRA(%d,%d,%d,%d) expected (191,128,64,255)\n", i, b, g, r, a);
            }
            bad++;
        }
    }
    int val_fail = test_validation(fd, rc.res_id, W, H);
    munmap(px, rc.mapped_size);
    ioctl(fd, VOSGPU_RES_DESTROY, &rc.res_id);
    close(fd);

    if (bad || val_fail) {
        printf("gpu3d_test: FAIL (%d bad pixels, val_fail=%d)\n", bad, val_fail);
        return 1;
    }
    printf("[TEST] gpu3d_test: PASS (virgl clear 64x64 BGRA + validation ok)\n");
    return 0;
}
