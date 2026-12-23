// FILE: kernel/include/virtio_net.h
// VirtIO-net MMIO driver interface for QEMU virt (RV64)

#pragma once

#include "common.h"

#define VIRTIO_NET_MTU 1514U

bool virtio_net_init(void);
bool virtio_net_ready(void);
void virtio_net_get_mac(uint8_t out_mac[6]);
int virtio_net_send(const void *eth_frame, size_t len);
int virtio_net_recv(void *out_frame, size_t max_len);
void virtio_net_ack_irq(void);
