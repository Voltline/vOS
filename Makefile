# vOS RV64 Kernel, Userland, and vFS Disk Image Makefile

BUILD_DIR  := build
SYSROOT    := sysroot
KERNEL_DIR := kernel
USER_DIR   := user

KERNEL_ELF := $(BUILD_DIR)/kernel.elf
KERNEL_MAP := $(BUILD_DIR)/kernel.map
DISK_IMG   := $(BUILD_DIR)/disk.img
LINKER_LD  := $(KERNEL_DIR)/arch/riscv/kernel.ld

USER_LD            := $(USER_DIR)/linker/user.ld
USER_INIT_ELF      := $(BUILD_DIR)/user_init.elf
USER_HELLO_ELF     := $(BUILD_DIR)/user_hello.elf
USER_MUSL_TEST_ELF  := $(BUILD_DIR)/user_musl_test.elf
USER_CPP_TEST_ELF   := $(BUILD_DIR)/user_cpp_test.elf
USER_SMP_TEST_ELF   := $(BUILD_DIR)/user_smp_test.elf
USER_NET_TEST_ELF   := $(BUILD_DIR)/user_net_test.elf
USER_POSIX_TEST_ELF := $(BUILD_DIR)/user_posix_test.elf
USER_KERNEL_TEST_ELF := $(BUILD_DIR)/user_kernel_test.elf
USER_FS_TEST_ELF    := $(BUILD_DIR)/user_fs_test.elf
USER_BASH_ELF       := $(BUILD_DIR)/user_bash.elf
USER_L25_HELLO_ELF  := $(BUILD_DIR)/user_l25_hello.elf
USER_VLANG_TOOL_ELF := $(BUILD_DIR)/user_vlang_tool.elf
USER_TOUCH_ELF      := $(BUILD_DIR)/user_touch.elf
USER_CP_ELF         := $(BUILD_DIR)/user_cp.elf
USER_HEAD_ELF       := $(BUILD_DIR)/user_head.elf
USER_TAIL_ELF       := $(BUILD_DIR)/user_tail.elf
USER_TREE_ELF       := $(BUILD_DIR)/user_tree.elf
USER_NL_ELF         := $(BUILD_DIR)/user_nl.elf
USER_SORT_ELF       := $(BUILD_DIR)/user_sort.elf
USER_UNIQ_ELF       := $(BUILD_DIR)/user_uniq.elf
USER_FIND_ELF       := $(BUILD_DIR)/user_find.elf
USER_HEXDUMP_ELF    := $(BUILD_DIR)/user_hexdump.elf
USER_CALC_ELF       := $(BUILD_DIR)/user_calc.elf
USER_VLANGC_ELF     := $(BUILD_DIR)/user_vlangc.elf
USER_LLC_ELF        := $(BUILD_DIR)/user_llc.elf
USER_LLD_ELF        := $(BUILD_DIR)/user_lld.elf
USER_SH_ELF         := $(BUILD_DIR)/user_sh.elf
USER_WC_ELF        := $(BUILD_DIR)/user_wc.elf
USER_GREP_ELF      := $(BUILD_DIR)/user_grep.elf

MUSL_LIBC    := $(SYSROOT)/usr/lib/libc.a
BUILTINS_LIB := $(SYSROOT)/usr/lib/libclang_rt.builtins.a
LIBCXX_LIB   := $(SYSROOT)/usr/lib/libc++.a
LLVM_CORE_LIB := $(SYSROOT)/usr/llvm/lib/libLLVMCore.a
L25RT_LIB    := $(SYSROOT)/usr/lib/libl25rt.a

VOS_CC    := ./toolchain/vos-cc
VOS_CXX   := ./toolchain/vos-cxx
L25_VOS   := ./toolchain/l25-vos
VLANG_VOS := ./toolchain/vlang-vos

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

KERNEL_CFLAGS := $(COMMON_FLAGS) -MMD -MP -I$(KERNEL_DIR)/include
USER_CFLAGS   := $(COMMON_FLAGS) -I$(USER_DIR)/include
LDFLAGS       := -T $(LINKER_LD) -Map=$(KERNEL_MAP)

KERNEL_C_SRCS := \
	$(KERNEL_DIR)/arch/riscv/trap.c \
	$(KERNEL_DIR)/core/kernel.c \
	$(KERNEL_DIR)/core/common.c \
	$(KERNEL_DIR)/core/smp.c \
	$(KERNEL_DIR)/core/random.c \
	$(KERNEL_DIR)/core/syscall.c \
	$(KERNEL_DIR)/mm/pmm.c \
	$(KERNEL_DIR)/mm/vmm.c \
	$(KERNEL_DIR)/mm/kheap.c \
	$(KERNEL_DIR)/proc/proc.c \
	$(KERNEL_DIR)/proc/sched.c \
	$(KERNEL_DIR)/proc/signal.c \
	$(KERNEL_DIR)/proc/elf.c \
	$(KERNEL_DIR)/fs/vfs.c \
	$(KERNEL_DIR)/fs/vfs_disk.c \
	$(KERNEL_DIR)/fs/tmpfs.c \
	$(KERNEL_DIR)/fs/devfs.c \
	$(KERNEL_DIR)/fs/pipe.c \
	$(KERNEL_DIR)/fs/lock.c \
	$(KERNEL_DIR)/drivers/plic.c \
	$(KERNEL_DIR)/drivers/tty.c \
	$(KERNEL_DIR)/drivers/virtio_blk.c \
	$(KERNEL_DIR)/drivers/virtio_net.c \
	$(KERNEL_DIR)/net/net.c

KERNEL_OBJS := $(patsubst $(KERNEL_DIR)/%.c,$(BUILD_DIR)/kernel/%.o,$(KERNEL_C_SRCS))

USER_ELFS := \
	$(USER_INIT_ELF) \
	$(USER_HELLO_ELF) \
	$(USER_MUSL_TEST_ELF) \
	$(USER_CPP_TEST_ELF) \
	$(USER_SMP_TEST_ELF) \
	$(USER_NET_TEST_ELF) \
	$(USER_POSIX_TEST_ELF) \
	$(USER_KERNEL_TEST_ELF) \
	$(USER_FS_TEST_ELF) \
	$(USER_BASH_ELF) \
	$(USER_L25_HELLO_ELF) \
	$(USER_VLANG_TOOL_ELF) \
	$(USER_TOUCH_ELF) \
	$(USER_CP_ELF) \
	$(USER_HEAD_ELF) \
	$(USER_TAIL_ELF) \
	$(USER_TREE_ELF) \
	$(USER_NL_ELF) \
	$(USER_SORT_ELF) \
	$(USER_UNIQ_ELF) \
	$(USER_FIND_ELF) \
	$(USER_HEXDUMP_ELF) \
	$(USER_CALC_ELF) \
	$(USER_VLANGC_ELF) \
	$(USER_LLC_ELF) \
	$(USER_LLD_ELF) \
	$(USER_SH_ELF) \
	$(USER_WC_ELF) \
	$(USER_GREP_ELF)

QEMU_FLAGS := -machine virt -smp 2 -m 512M -bios default -nographic --no-reboot \
              -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
              -device virtio-blk-device,drive=hd0 \
              -netdev user,id=net0 \
              -device virtio-net-device,netdev=net0 \
              -kernel $(KERNEL_ELF)

.PHONY: all kernel disk musl libcxx llvm l25rt objs run test clean distclean

all: kernel disk

kernel: $(KERNEL_ELF)

disk: $(DISK_IMG)

musl: $(MUSL_LIBC) $(BUILTINS_LIB)

libcxx: $(LIBCXX_LIB)

llvm: $(LLVM_CORE_LIB)

l25rt: $(L25RT_LIB)

objs: $(KERNEL_OBJS)

$(MUSL_LIBC):
	./toolchain/build_musl.sh

$(BUILTINS_LIB): $(MUSL_LIBC)
	./toolchain/build_builtins.sh

$(LIBCXX_LIB): $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_libcxx.sh

$(LLVM_CORE_LIB): $(LIBCXX_LIB)
	./toolchain/build_llvm_target.sh

$(L25RT_LIB): $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_l25rt.sh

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

$(USER_MUSL_TEST_ELF): $(USER_DIR)/apps/musl_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_CPP_TEST_ELF): $(USER_DIR)/apps/cpp_test.cpp $(LIBCXX_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CXX) -std=c++20 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_SMP_TEST_ELF): $(USER_DIR)/apps/smp_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_POSIX_TEST_ELF): $(USER_DIR)/apps/posix_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_KERNEL_TEST_ELF): $(USER_DIR)/apps/kernel_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_FS_TEST_ELF): $(USER_DIR)/apps/fs_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_BASH_ELF): $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_bash.sh $@

$(USER_SH_ELF): $(USER_DIR)/apps/sh.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_WC_ELF): $(USER_DIR)/apps/wc.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_GREP_ELF): $(USER_DIR)/apps/grep.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_L25_HELLO_ELF): $(USER_DIR)/apps/l25_hello.l25 $(L25RT_LIB)
	@mkdir -p $(dir $@)
	$(L25_VOS) $< -o $@

$(USER_VLANG_TOOL_ELF): $(USER_DIR)/apps/vlang_tool.vl $(L25RT_LIB)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $< -o $@

$(BUILD_DIR)/user_%.elf: $(USER_DIR)/apps/%.vl $(L25RT_LIB)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $< -o $@

$(USER_VLANGC_ELF): $(LLVM_CORE_LIB)
	./toolchain/build_vlangc_target.sh $@

$(USER_LLC_ELF) $(USER_LLD_ELF): $(LLVM_CORE_LIB)
	./toolchain/build_llc_lld_target.sh $(USER_LLC_ELF) $(USER_LLD_ELF)

$(DISK_IMG): $(USER_ELFS) toolchain/mkvfs.py
	python3 toolchain/mkvfs.py -o $@ --size-mb 256 \
		--file /bin/init=$(USER_INIT_ELF) \
		--file /bin/hello=$(USER_HELLO_ELF) \
		--file /bin/musl_test=$(USER_MUSL_TEST_ELF) \
		--file /bin/cpp_test=$(USER_CPP_TEST_ELF) \
		--file /bin/smp_test=$(USER_SMP_TEST_ELF) \
		--file /bin/net_test=$(USER_NET_TEST_ELF) \
		--file /bin/posix_test=$(USER_POSIX_TEST_ELF) \
		--file /bin/kernel_test=$(USER_KERNEL_TEST_ELF) \
		--file /bin/fs_test=$(USER_FS_TEST_ELF) \
		--file /bin/bash=$(USER_BASH_ELF) \
		--file /bin/l25_hello=$(USER_L25_HELLO_ELF) \
		--file /bin/vlang_tool=$(USER_VLANG_TOOL_ELF) \
		--file /bin/touch=$(USER_TOUCH_ELF) \
		--file /bin/cp=$(USER_CP_ELF) \
		--file /bin/head=$(USER_HEAD_ELF) \
		--file /bin/tail=$(USER_TAIL_ELF) \
		--file /bin/tree=$(USER_TREE_ELF) \
		--file /bin/nl=$(USER_NL_ELF) \
		--file /bin/sort=$(USER_SORT_ELF) \
		--file /bin/uniq=$(USER_UNIQ_ELF) \
		--file /bin/find=$(USER_FIND_ELF) \
		--file /bin/hexdump=$(USER_HEXDUMP_ELF) \
		--file /bin/calc=$(USER_CALC_ELF) \
		--file /bin/vlangc=$(USER_VLANGC_ELF) \
		--file /bin/llc=$(USER_LLC_ELF) \
		--file /bin/ld.lld=$(USER_LLD_ELF) \
		--file /bin/sh=$(USER_SH_ELF) \
		--file /bin/wc=$(USER_WC_ELF) \
		--file /bin/grep=$(USER_GREP_ELF) \
		--file /usr/lib/crt1.o=$(SYSROOT)/usr/lib/crt1.o \
		--file /usr/lib/crti.o=$(SYSROOT)/usr/lib/crti.o \
		--file /usr/lib/crtn.o=$(SYSROOT)/usr/lib/crtn.o \
		--file /usr/lib/libc.a=$(SYSROOT)/usr/lib/libc.a \
		--file /usr/lib/libclang_rt.builtins.a=$(SYSROOT)/usr/lib/libclang_rt.builtins.a \
		--file /usr/lib/libl25rt.a=$(SYSROOT)/usr/lib/libl25rt.a \
		--file /home/calc.vl=$(USER_DIR)/apps/calc.vl

$(BUILD_DIR)/kernel/%.o: $(KERNEL_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) $(LINKER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) $(LDFLAGS) -o $@ $(KERNEL_OBJS)

-include $(KERNEL_OBJS:.o=.d)

run: $(KERNEL_ELF) $(DISK_IMG)
	$(QEMU) -serial mon:stdio $(QEMU_FLAGS)

test: $(KERNEL_ELF) $(DISK_IMG)
	python3 tests/smoke.py $(KERNEL_ELF) $(DISK_IMG)

clean:
	rm -rf $(BUILD_DIR)/kernel $(BUILD_DIR)/user $(KERNEL_ELF) $(KERNEL_MAP) $(DISK_IMG) $(USER_ELFS)

distclean:
	rm -rf $(BUILD_DIR) $(SYSROOT)
