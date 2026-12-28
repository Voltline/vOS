// FILE: kernel/include/virtio_mmio.h
// Shared VirtIO-MMIO transport for the GPU and input drivers: probing, feature negotiation,
// split virtqueues, and interrupt routing. Legacy (v1) and modern (v2) transports both work.

#pragma once

#include "common.h"

#define VIRTIO_DEV_GPU   16U
#define VIRTIO_DEV_INPUT 18U
#define VIRTIO_DEV_SND   25U

#define VRING_DESC_F_NEXT  1U
#define VRING_DESC_F_WRITE 2U

struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct vring_used_elem {
    uint32_t id;
    uint32_t len;
};

struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[];
};

struct virtq {
    uint16_t size;
    uint16_t last_used;
    struct vring_desc *desc;
    volatile uint16_t *avail; // flags, idx, ring[size]
    volatile struct vring_used *used;
};

struct virtio_dev {
    uintptr_t base;
    uint32_t version;
    int slot;
};

// Find the first device of `device_id` in a slot at or after `*slot`; `*slot` moves past it.
bool virtio_mmio_find(uint32_t device_id, int *slot, struct virtio_dev *out);
// Reset, acknowledge, and accept `features` (bits 0..31); modern devices also get VERSION_1.
bool virtio_mmio_begin(struct virtio_dev *d, uint32_t features);
uint32_t virtio_mmio_device_features(struct virtio_dev *d);
bool virtio_mmio_queue(struct virtio_dev *d, uint32_t index, uint16_t size, struct virtq *q);
void virtio_mmio_ready(struct virtio_dev *d);
void virtio_mmio_notify(struct virtio_dev *d, uint32_t queue);
uint32_t virtio_mmio_ack(struct virtio_dev *d); // Acknowledge and return the interrupt status
uint8_t virtio_cfg_read8(struct virtio_dev *d, uint32_t off);
uint32_t virtio_cfg_read32(struct virtio_dev *d, uint32_t off);
void virtio_cfg_write8(struct virtio_dev *d, uint32_t off, uint8_t v);
void virtio_cfg_write32(struct virtio_dev *d, uint32_t off, uint32_t v);

void virtq_push(struct virtq *q, uint16_t head); // Offer a descriptor chain to the device
bool virtq_pop(struct virtq *q, uint32_t *id, uint32_t *len);

// Slots: virtio_mmio_find() claims the slot it returns; virtio_mmio_claim() marks one a driver
// probed itself. virtio_mmio_probe() reads any slot: false if it holds no device.
void virtio_mmio_claim(int slot);
bool virtio_mmio_claimed(int slot);
bool virtio_mmio_probe(int slot, struct virtio_dev *out, uint32_t *device_id);
void virtio_mmio_clear_irq(struct virtio_dev *d); // Turn the line off and drop its handler

// Route the device's interrupt line to `handler`, which runs in interrupt context.
void virtio_mmio_set_irq(struct virtio_dev *d, void (*handler)(void *arg), void *arg);
bool virtio_mmio_dispatch(uint32_t irq); // From trap_device_irq(); false if no handler

// Drivers built on this transport
void virtio_gpu_init(void);
void virtio_gpu_irq_ready(void);
void virtio_gpu_tick(void); // From the timer interrupt: push the framebuffer to the display
bool virtio_gpu_present(void);
bool virtio_gpu_has_3d(void);
bool virtio_gpu_has_blob(void);
bool virtio_gpu_has_ctx_init(void);
void virtio_gpu_3d_init(void);
// Shows 3D resource res_id (w x h) on scanout 0, or the framebuffer again with res_id 0;
// 0 on success. virtio_gpu_flush_3d sends a rectangle of the shown 3D resource, and
// virtio_gpu_scanout_resource says which resource scanout 0 shows.
int virtio_gpu_scanout_3d(uint32_t res_id, uint32_t w, uint32_t h);
int virtio_gpu_flush_3d(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void virtio_gpu_record_flush_time(uint32_t seq, uint32_t pixels, uint64_t submit_ns,
                                  uint64_t done_ns, uint32_t flags);
uint32_t virtio_gpu_scanout_resource(void);
uint32_t virtio_gpu_num_capsets(void);
uint32_t virtio_gpu_3d_cmd(paddr_t req_pa, uint32_t req_len, paddr_t resp_pa, uint32_t resp_len);
uint32_t virtio_gpu_3d_cmd2(paddr_t req1_pa, uint32_t req1_len, paddr_t req2_pa, uint32_t req2_len,
                            paddr_t resp_pa, uint32_t resp_len);
int virtio_gpu_3d_async_acquire(void);
void virtio_gpu_3d_async_submit(int slot, paddr_t req1_pa, uint32_t req1_len,
                                paddr_t req2_pa, uint32_t req2_len,
                                paddr_t resp_pa, uint32_t resp_len, uint64_t fence_id);
void virtio_gpu_3d_wait_fence(uint64_t fence_id);
void virtio_input_init(void);
int virtio_input_count(void);
void virtio_snd_init(void);
bool virtio_snd_present(void);
struct vnode_ops;
struct vnode;
const struct vnode_ops *virtio_gpu_fb_ops(void);
const struct vnode_ops *virtio_gpu_3d_ops(void);
const struct vnode_ops *virtio_input_ops(void);
const struct vnode_ops *virtio_snd_dsp_ops(void);
const struct vnode_ops *virtio_snd_mixer_ops(void);
void virtio_gpu_set_node(struct vnode *vn); // The /dev/fb0 vnode, to tell whether it is in use
