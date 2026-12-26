// device.c - devices: the worker threads, their tile buffers, and what vitra_info reports
#define _GNU_SOURCE
#include "internal.h"

#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t hart_count(void)
{
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) return (uint32_t)n;
    }
    return 1;
}

vitra_result vitra_device_create(const vitra_device_desc *d, vitra_device **out)
{
    if (!out) return VITRA_ERROR_INVALID;
    *out = NULL;
    vitra_device_desc desc = {0};
    if (d) memcpy(&desc, d, d->struct_size && d->struct_size < sizeof(desc) ? d->struct_size : sizeof(desc));
    vitra_device *dev = calloc(1, sizeof(*dev));
    if (!dev) return VITRA_ERROR_OUT_OF_MEMORY;
    const char *v = getenv("VITRA_VALIDATE");
    dev->validate = (desc.flags & VITRA_DEVICE_VALIDATE) || (v && v[0] == '1');
    const char *st = getenv("VITRA_STATS");
    dev->stats = st && st[0] == '1';
    uint32_t n = desc.workers ? desc.workers : hart_count();
    const char *w = getenv("VITRA_WORKERS");
    if (w && atoi(w) > 0) n = (uint32_t)atoi(w);
    if (n > 64) n = 64;
    dev->workers = n;
    dev->worker = calloc(n, sizeof(vt_worker));
    if (!dev->worker) { free(dev); return VITRA_ERROR_OUT_OF_MEMORY; }
    for (uint32_t i = 0; i < n; i++) dev->worker[i].index = (int)i;
    pthread_mutex_init(&dev->run, NULL);
    pthread_mutex_init(&dev->qlock, NULL);
    pthread_cond_init(&dev->qcond, NULL);
    pthread_cond_init(&dev->qidle, NULL);
    dev->pool = vt_pool_create(dev, n);
    if (!dev->pool) { free(dev->worker); free(dev); return VITRA_ERROR_OUT_OF_MEMORY; }
#if defined(__riscv)
    const char *arch = "riscv64";
#elif defined(__aarch64__)
    const char *arch = "aarch64";
#else
    const char *arch = "host";
#endif
#if defined(__riscv_vector)
    const char *simd = ", rvv";
#elif defined(__ARM_NEON)
    const char *simd = ", neon";
#else
    const char *simd = "";
#endif
    dev->gpu = vt_virgl_create();
    if (dev->gpu) {
        snprintf(dev->renderer, sizeof(dev->renderer), "vitra virgl gpu (virtio-gpu-3d, %s)", arch);
    } else {
        snprintf(dev->renderer, sizeof(dev->renderer), "vitra software rasterizer (%s%s)", arch, simd);
    }
    *out = dev;
    return VITRA_OK;
}

int vitra_device_gpu(vitra_device *dev)
{
    return dev && dev->gpu ? 1 : 0;
}

void vitra_device_destroy(vitra_device *dev)
{
    if (!dev) return;
    vt_submitter_drain(dev, true);
    vt_virgl_destroy(dev->gpu);
    dev->gpu = NULL;
    pthread_cond_destroy(&dev->qidle);
    pthread_cond_destroy(&dev->qcond);
    pthread_mutex_destroy(&dev->qlock);
    pthread_mutex_destroy(&dev->run);
    vt_pool_destroy(dev->pool);
    for (uint32_t i = 0; i < dev->nfree_blocks; i++) free(dev->free_blocks[i]);
    free(dev->free_blocks);
    free(dev->vcache);
    free(dev->lcache);
    free(dev->worker);
    free(dev);
}

void vitra_info(vitra_device *dev, vitra_info_out *out)
{
    memset(out, 0, sizeof(*out));
    out->version = VITRA_VERSION;
    out->workers = dev->workers;
#if defined(__riscv_vector) || defined(__ARM_NEON)
    out->simd = 1;
#endif
    out->max_target_size = VITRA_MAX_TARGET_SIZE;
    out->tile_size = VT_TILE;
    out->renderer = dev->renderer;
}

const char *vitra_result_name(vitra_result r)
{
    switch (r) {
    case VITRA_OK: return "VITRA_OK";
    case VITRA_ERROR_INVALID: return "VITRA_ERROR_INVALID";
    case VITRA_ERROR_OUT_OF_MEMORY: return "VITRA_ERROR_OUT_OF_MEMORY";
    case VITRA_ERROR_DEVICE_LOST: return "VITRA_ERROR_DEVICE_LOST";
    case VITRA_ERROR_TIMEOUT: return "VITRA_ERROR_TIMEOUT";
    case VITRA_ERROR_UNSUPPORTED: return "VITRA_ERROR_UNSUPPORTED";
    }
    return "VITRA_ERROR_?";
}
