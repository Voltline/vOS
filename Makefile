# vOS RV64 Kernel and Userland Makefile

BUILD_DIR  := build
KERNEL_DIR := kernel
USER_DIR   := user
KERNEL_ELF := $(BUILD_DIR)/kernel.elf
KERNEL_MAP := $(BUILD_DIR)/kernel.map
LINKER_LD  := $(KERNEL_DIR)/kernel.ld
USER_ELF   := $(BUILD_DIR)/user_hello.elf
USER_LD    := $(USER_DIR)/user.ld

# Override GNU Make's built-in default `CC = cc` (Apple Clang lacks RISC-V target),
# while still allowing explicit `make CC=...` overrides from the command line or environment.
ifeq ($(origin CC),default)
CC := $(shell if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then echo /opt/homebrew/opt/llvm/bin/clang; else echo clang; fi)
endif

LD_LLD ?= $(shell if [ -x /opt/homebrew/opt/lld/bin/ld.lld ]; then echo /opt/homebrew/opt/lld/bin/ld.lld; elif [ -x /opt/homebrew/opt/llvm/bin/ld.lld ]; then echo /opt/homebrew/opt/llvm/bin/ld.lld; else echo ld.lld; fi)
QEMU ?= qemu-system-riscv64

COMMON_FLAGS := -std=c11 -O2 -g3 -Wall -Wextra -Werror \
                --target=riscv64 -march=rv64imac -mabi=lp64 -mcmodel=medany \
                -ffreestanding -nostdlib

CFLAGS  := $(COMMON_FLAGS)
ASFLAGS := --target=riscv64 -march=rv64imac -mabi=lp64 -mcmodel=medany
LDFLAGS := -T $(LINKER_LD) -Map=$(KERNEL_MAP)

KERNEL_C_SRCS := \
	$(KERNEL_DIR)/kernel.c \
	$(KERNEL_DIR)/common.c \
	$(KERNEL_DIR)/syscall.c \
	$(KERNEL_DIR)/trap.c \
	$(KERNEL_DIR)/pmm.c \
	$(KERNEL_DIR)/vmm.c \
	$(KERNEL_DIR)/proc.c \
	$(KERNEL_DIR)/elf.c

KERNEL_C_OBJS := $(patsubst $(KERNEL_DIR)/%.c,$(BUILD_DIR)/%.o,$(KERNEL_C_SRCS))
USER_EMBED_OBJ := $(BUILD_DIR)/user_embed.o
KERNEL_OBJS := $(KERNEL_C_OBJS) $(USER_EMBED_OBJ)

.PHONY: all kernel objs run test clean

all: kernel

kernel: $(KERNEL_ELF)

objs: $(KERNEL_OBJS)

$(BUILD_DIR)/user_hello.o: $(USER_DIR)/hello.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(COMMON_FLAGS) -c $< -o $@

$(USER_ELF): $(BUILD_DIR)/user_hello.o $(USER_LD)
	@mkdir -p $(BUILD_DIR)
	$(LD_LLD) -T $(USER_LD) -o $@ $(BUILD_DIR)/user_hello.o

$(USER_EMBED_OBJ): $(KERNEL_DIR)/user_embed.S $(USER_ELF)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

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
