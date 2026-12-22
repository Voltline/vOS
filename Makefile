# vOS RV64 Kernel Makefile

BUILD_DIR  := build
KERNEL_DIR := kernel
KERNEL_ELF := $(BUILD_DIR)/kernel.elf
KERNEL_MAP := $(BUILD_DIR)/kernel.map
LINKER_LD  := $(KERNEL_DIR)/kernel.ld

# Override GNU Make's built-in default `CC = cc` (Apple Clang lacks RISC-V target),
# while still allowing explicit `make CC=...` overrides from the command line or environment.
ifeq ($(origin CC),default)
CC := $(shell if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then echo /opt/homebrew/opt/llvm/bin/clang; else echo clang; fi)
endif

LD_LLD ?= $(shell if [ -x /opt/homebrew/opt/lld/bin/ld.lld ]; then echo /opt/homebrew/opt/lld/bin/ld.lld; elif [ -x /opt/homebrew/opt/llvm/bin/ld.lld ]; then echo /opt/homebrew/opt/llvm/bin/ld.lld; else echo ld.lld; fi)
QEMU ?= qemu-system-riscv64

CFLAGS := -std=c11 -O2 -g3 -Wall -Wextra -Werror \
          --target=riscv64 -march=rv64imac -mabi=lp64 -mcmodel=medany \
          -ffreestanding -nostdlib

LDFLAGS := -T $(LINKER_LD) -Map=$(KERNEL_MAP)

KERNEL_SRCS := \
	$(KERNEL_DIR)/kernel.c \
	$(KERNEL_DIR)/common.c \
	$(KERNEL_DIR)/syscall.c \
	$(KERNEL_DIR)/trap.c \
	$(KERNEL_DIR)/pmm.c \
	$(KERNEL_DIR)/vmm.c

KERNEL_OBJS := $(patsubst $(KERNEL_DIR)/%.c,$(BUILD_DIR)/%.o,$(KERNEL_SRCS))

.PHONY: all kernel objs run test clean

all: kernel

kernel: $(KERNEL_ELF)

objs: $(KERNEL_OBJS)

$(BUILD_DIR)/%.o: $(KERNEL_DIR)/%.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) $(LINKER_LD)
	@mkdir -p $(BUILD_DIR)
	$(LD_LLD) $(LDFLAGS) -o $@ $(KERNEL_OBJS)

run: $(KERNEL_ELF)
	$(QEMU) -machine virt -bios default -nographic -serial mon:stdio --no-reboot \
		-kernel $(KERNEL_ELF)

test: $(KERNEL_ELF)
	python3 tests/smoke.py $(KERNEL_ELF)

clean:
	rm -rf $(BUILD_DIR)
