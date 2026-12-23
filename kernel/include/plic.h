// FILE: kernel/include/plic.h
// RISC-V Platform-Level Interrupt Controller (QEMU virt)

#pragma once

#include "common.h"

#define PLIC_IRQ_VIRTIO0 1 // Slots 0..7 use IRQs 1..8
#define PLIC_IRQ_UART0   10

void plic_enable_irq(uint32_t irq); // Call before plic_init_hart()
void plic_init_hart(uint64_t hartid);
void plic_handle_irq(void);
