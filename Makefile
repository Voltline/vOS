# vOS RV64 Kernel and Userland Makefile

BUILD_DIR  := build
SYSROOT    := sysroot
KERNEL_DIR := kernel
USER_DIR   := user

KERNEL_ELF := $(BUILD_DIR)/kernel.elf
KERNEL_MAP := $(BUILD_DIR)/kernel.map
LINKER_LD  := $(KERNEL_DIR)/arch/riscv/kernel.ld

USER_LD            := $(USER_DIR)/linker/user.ld
USER_INIT_ELF      := $(BUILD_DIR)/user_init.elf
USER_HELLO_ELF     := $(BUILD_DIR)/user_hello.elf
USER_MUSL_TEST_ELF := $(BUILD_DIR)/user_musl_test.elf
MUSL_LIBC          := $(SYSROOT)/usr/lib/libc.a
BUILTINS_LIB       := $(SYSROOT)/usr/lib/libclang_rt.builtins.a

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

KERNEL_CFLAGS := $(COMMON_FLAGS) -I$(KERNEL_DIR)/include
USER_CFLAGS   := $(COMMON_FLAGS) -I$(USER_DIR)/include
MUSL_CFLAGS   := -std=c11 -O2 -g3 -Wall -Wextra -Werror \
                 --target=riscv64-unknown-linux-musl -march=rv64gc -mabi=lp64d -mcmodel=medany \
                 -fno-stack-protector -nostdinc -isystem $(SYSROOT)/usr/include
ASFLAGS       := --target=riscv64 -march=rv64imac -mabi=lp64 -mcmodel=medany
LDFLAGS       := -T $(LINKER_LD) -Map=$(KERNEL_MAP)

KERNEL_C_SRCS := \
	$(KERNEL_DIR)/arch/riscv/trap.c \
	$(KERNEL_DIR)/core/kernel.c \
	$(KERNEL_DIR)/core/common.c \
	$(KERNEL_DIR)/core/syscall.c \
	$(KERNEL_DIR)/mm/pmm.c \
	$(KERNEL_DIR)/mm/vmm.c \
	$(KERNEL_DIR)/mm/kheap.c \
	$(KERNEL_DIR)/proc/proc.c \
	$(KERNEL_DIR)/proc/elf.c \
	$(KERNEL_DIR)/fs/vfs.c

KERNEL_C_OBJS  := $(patsubst $(KERNEL_DIR)/%.c,$(BUILD_DIR)/kernel/%.o,$(KERNEL_C_SRCS))
USER_EMBED_OBJ := $(BUILD_DIR)/kernel/arch/riscv/user_embed.o
KERNEL_OBJS    := $(KERNEL_C_OBJS) $(USER_EMBED_OBJ)

.PHONY: all kernel musl objs run test clean distclean

all: kernel

kernel: $(KERNEL_ELF)

musl: $(MUSL_LIBC)

objs: $(KERNEL_OBJS)

$(MUSL_LIBC):
	./toolchain/build_musl.sh

$(BUILTINS_LIB): $(MUSL_LIBC)
	./toolchain/build_builtins.sh

$(BUILD_DIR)/user/init.o: $(USER_DIR)/apps/init.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/hello.o: $(USER_DIR)/apps/hello.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(USER_INIT_ELF): $(BUILD_DIR)/user/init.o $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) -T $(USER_LD) -o $@ $<

$(USER_HELLO_ELF): $(BUILD_DIR)/user/hello.o $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) -T $(USER_LD) -o $@ $<

$(BUILD_DIR)/user/musl_test.o: $(USER_DIR)/apps/musl_test.c $(MUSL_LIBC)
	@mkdir -p $(dir $@)
	$(CC) $(MUSL_CFLAGS) -c $< -o $@

$(USER_MUSL_TEST_ELF): $(BUILD_DIR)/user/musl_test.o $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(LD_LLD) -static --gc-sections -o $@ \
		$(SYSROOT)/usr/lib/crt1.o \
		$(SYSROOT)/usr/lib/crti.o \
		$(BUILD_DIR)/user/musl_test.o \
		$(MUSL_LIBC) \
		$(BUILTINS_LIB) \
		$(SYSROOT)/usr/lib/crtn.o

$(USER_EMBED_OBJ): $(KERNEL_DIR)/arch/riscv/user_embed.S $(USER_INIT_ELF) $(USER_HELLO_ELF) $(USER_MUSL_TEST_ELF)
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/kernel/%.o: $(KERNEL_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) $(LINKER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) $(LDFLAGS) -o $@ $(KERNEL_OBJS)

run: $(KERNEL_ELF)
	$(QEMU) -machine virt -bios default -nographic -serial mon:stdio --no-reboot \
		-kernel $(KERNEL_ELF)

test: $(KERNEL_ELF)
	python3 tests/smoke.py $(KERNEL_ELF)

clean:
	rm -rf $(BUILD_DIR)/kernel $(BUILD_DIR)/user $(KERNEL_ELF) $(KERNEL_MAP) \
		$(USER_INIT_ELF) $(USER_HELLO_ELF) $(USER_MUSL_TEST_ELF)

distclean:
	rm -rf $(BUILD_DIR) $(SYSROOT)
