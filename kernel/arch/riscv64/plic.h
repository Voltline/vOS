// FILE: kernel/arch/riscv64/plic.h
// RISC-V Platform-Level Interrupt Controller (QEMU virt)

#pragma once

#include "common.h"

void plic_handle_irq(void);
