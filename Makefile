# vOS Kernel, Userland, and vFS Disk Image Makefile

# Target architecture: the kernel's kernel/arch/$(ARCH)/ and the userland triple
ARCH ?= riscv64

# RISC-V builds go to build/ and sysroot/; other architectures to build/<arch>/.
ifeq ($(ARCH),riscv64)
BUILD_DIR  := build
SYSROOT    := sysroot
else
BUILD_DIR  := build/$(ARCH)
SYSROOT    := $(BUILD_DIR)/sysroot
endif
export VOS_ARCH := $(ARCH)
export VOS_SYSROOT := $(abspath $(SYSROOT))
KERNEL_DIR := kernel
USER_DIR   := user

KERNEL_ELF := $(BUILD_DIR)/kernel.elf
KERNEL_IMG := $(BUILD_DIR)/kernel.img # Linux arm64 Image, for AArch64
KERNEL_MAP := $(BUILD_DIR)/kernel.map
DISK_IMG   := $(BUILD_DIR)/disk.img
ARCH_DIR   := $(KERNEL_DIR)/arch/$(ARCH)
LINKER_LD  := $(ARCH_DIR)/kernel.ld

USER_LD            := $(USER_DIR)/linker/user.ld
USER_INIT_ELF      := $(BUILD_DIR)/user_init.elf
USER_HELLO_ELF     := $(BUILD_DIR)/user_hello.elf
USER_MUSL_TEST_ELF  := $(BUILD_DIR)/user_musl_test.elf
USER_CPP_TEST_ELF   := $(BUILD_DIR)/user_cpp_test.elf
USER_SMP_TEST_ELF   := $(BUILD_DIR)/user_smp_test.elf
USER_NET_TEST_ELF   := $(BUILD_DIR)/user_net_test.elf
USER_POSIX_TEST_ELF := $(BUILD_DIR)/user_posix_test.elf
USER_KERNEL_TEST_ELF := $(BUILD_DIR)/user_kernel_test.elf
SHARED_LIBS  := $(BUILD_DIR)/shared-libs
SHARED_STAMP := $(SHARED_LIBS)/libc++.so.1
USER_DYN_LIB := $(BUILD_DIR)/libdyntest.so
USER_DYN_TEST_ELF := $(BUILD_DIR)/user_dyn_test.elf
USER_PTY_TEST_ELF   := $(BUILD_DIR)/user_pty_test.elf
USER_MM_TEST_ELF    := $(BUILD_DIR)/user_mm_test.elf
USER_FBTEST_ELF     := $(BUILD_DIR)/user_fbtest.elf
USER_SDL_DEMO_ELF   := $(BUILD_DIR)/user_sdl_demo.elf
# The window server (Phase 20 step 3), its client libraries, and demo clients
DISPLAY_SRC         := $(wildcard $(USER_DIR)/display/*.vl)
LOCALE_FILES        := $(wildcard $(USER_DIR)/share/locale/*.txt)
ICON_FILES          := $(wildcard $(USER_DIR)/share/icons/*.vicon $(USER_DIR)/share/icons/symbols/*.vicon $(USER_DIR)/share/pictures/*.vicon)
USER_VDISPLAY_ELF   := $(BUILD_DIR)/user_vdisplay.elf
USER_WSDEMO_ELF     := $(BUILD_DIR)/user_wsdemo.elf
USER_IMDEMO_ELF     := $(BUILD_DIR)/user_imdemo.elf
USER_WSHELLO_ELF    := $(BUILD_DIR)/user_wshello.elf
VITRA_LIB           := $(SYSROOT)/usr/lib/libvitra.a
VITRA_HEADERS       := $(SYSROOT)/usr/include/vitra.h $(SYSROOT)/usr/include/vitra_math.h
USER_VITRA_TEST_ELF := $(BUILD_DIR)/user_vitra_test.elf
USER_VITRA_CUBE_ELF := $(BUILD_DIR)/user_vitra_cube.elf
USER_VITRA_CUBE_VL_ELF := $(BUILD_DIR)/user_vitra_cube_vl.elf
USER_VITRA_OBJ_ELF  := $(BUILD_DIR)/user_vitra_obj.elf
USER_VITRA_SHOWCASE_ELF := $(BUILD_DIR)/user_vitra_showcase.elf
USER_VITRA_TUNNEL_ELF := $(BUILD_DIR)/user_vitra_tunnel.elf
USER_VSLC_ELF       := $(BUILD_DIR)/user_vslc.elf
USER_VITRA_VSL_TEST_ELF := $(BUILD_DIR)/user_vitra_vsl_test.elf
USER_VITRA_GPU_TEST_ELF := $(BUILD_DIR)/user_vitra_gpu_test.elf
HOST_VSLC           := build/vslc
VITRA_KNOT_OBJ      := $(BUILD_DIR)/vitra/knot.obj
VITRA_KNOT_GLB      := $(BUILD_DIR)/vitra/knot.glb
VITRA_PHONG_VSL_H   := $(BUILD_DIR)/vitra/phong_vsl.h
VITRA_TUNNEL_VSL_H  := $(BUILD_DIR)/vitra/tunnel_vsl.h
USER_VTERM_ELF      := $(BUILD_DIR)/user_vterm.elf
USER_VSHELL_ELF     := $(BUILD_DIR)/user_vshell.elf
USER_VCLOCK_ELF     := $(BUILD_DIR)/user_vclock.elf
USER_VLENS_ELF      := $(BUILD_DIR)/user_vlens.elf
USER_VOPEN_ELF      := $(BUILD_DIR)/user_vopen.elf
USER_VTRASH_ELF     := $(BUILD_DIR)/user_vtrash.elf
USER_VNOTIFY_ELF    := $(BUILD_DIR)/user_vnotify.elf
VISOR_SRC           := $(wildcard $(USER_DIR)/visor/visor/*.vl)
PREFS_SRC           := $(wildcard $(USER_DIR)/apps/prefs/*.vl)
USER_VISOR_TEST_ELF := $(BUILD_DIR)/user_visor_test.elf
USER_VISOR_HELLO_ELF := $(BUILD_DIR)/user_visor_hello.elf
USER_KIT_TEST_ELF   := $(BUILD_DIR)/user_kit_test.elf
USER_UI_TEST_ELF    := $(BUILD_DIR)/user_ui_test.elf
USER_SCENE_TEST_ELF := $(BUILD_DIR)/user_scene_test.elf
USER_TODO_ELF       := $(BUILD_DIR)/user_visor_todo.elf
USER_KITDEMO_ELF    := $(BUILD_DIR)/user_visor_kitdemo.elf
USER_VGREETER_ELF   := $(BUILD_DIR)/user_vgreeter.elf
USER_VVIEW_ELF      := $(BUILD_DIR)/user_vview.elf
DISPLAY_LIB         := $(SYSROOT)/usr/lib/libvosdisplay.a
DISPLAY_HEADER      := $(SYSROOT)/usr/include/vos_display.h
DSP_HEADER          := $(SYSROOT)/usr/include/vos_dsp.h
# FreeType and the DejaVu fonts, for text in window server clients
FREETYPE_LIB        := $(SYSROOT)/usr/lib/libfreetype.a
# Source Sans 3 for the interface, Noto Sans Mono and Inconsolata for terminals (Lucid)
FONTS_STAMP         := build/fonts/source-sans/SourceSans3-Regular.ttf
SDL_EXAMPLES        := $(BUILD_DIR)/sdl-examples
SDL_STAMP           := $(SDL_EXAMPLES)/testsprite2
USER_FS_TEST_ELF    := $(BUILD_DIR)/user_fs_test.elf
USER_CLONE_TEST_ELF := $(BUILD_DIR)/user_clone_test.elf
USER_TIMER_TEST_ELF := $(BUILD_DIR)/user_timer_test.elf
USER_UNIX_TEST_ELF  := $(BUILD_DIR)/user_unix_test.elf
LIBC_TEST_STAMP     := $(BUILD_DIR)/libc-test/run-libc-test.sh
POSIX_TEST_STAMP    := $(BUILD_DIR)/posix-test/run-posix-test.sh
USER_DNS_TEST_ELF   := $(BUILD_DIR)/user_dns_test.elf
USER_VPROF_ELF      := $(BUILD_DIR)/user_vprof.elf
USER_KCOV_TEST_ELF  := $(BUILD_DIR)/user_kcov_test.elf
USER_ASID_TEST_ELF  := $(BUILD_DIR)/user_asid_test.elf
USER_HUGE_TEST_ELF  := $(BUILD_DIR)/user_huge_test.elf
USER_OOM_TEST_ELF   := $(BUILD_DIR)/user_oom_test.elf
USER_SWAP_TEST_ELF  := $(BUILD_DIR)/user_swap_test.elf
USER_CAP_TEST_ELF   := $(BUILD_DIR)/user_cap_test.elf
USER_PORT_TEST_ELF  := $(BUILD_DIR)/user_port_test.elf
USER_VRNGD_ELF      := $(BUILD_DIR)/user_vrngd.elf
USER_DRV_TEST_ELF   := $(BUILD_DIR)/user_drv_test.elf
USER_LAUNCHD_ELF    := $(BUILD_DIR)/user_launchd.elf
USER_LAUNCHD_TEST_ELF := $(BUILD_DIR)/user_launchd_test.elf
USER_GENCAT_ELF     := $(BUILD_DIR)/user_gencat.elf
# POSIX utilities written for vOS (user/apps/posix), installed in /usr/bin, and those taken from
# other projects (toolchain/build_posix_tools.sh), installed under /usr
POSIX_C_TOOLS       := asa at compress csplit ctags getconf gettext iconv join locale localedef msgfmt \
                       newgrp pathchk pax pr what who write xgettext
POSIX_C_ELFS        := $(POSIX_C_TOOLS:%=$(BUILD_DIR)/posix/%.elf)
POSIX_TOOLS_STAMP   := $(BUILD_DIR)/posix-tools/bin/m4
USER_WQ_TEST_ELF    := $(BUILD_DIR)/user_wq_test.elf
USER_POOL_TEST_ELF  := $(BUILD_DIR)/user_pool_test.elf
USER_GPU3D_TEST_ELF := $(BUILD_DIR)/user_gpu3d_test.elf
VOS_CAP_FFI_OBJ     := $(BUILD_DIR)/vos_cap_ffi.o
USER_BLK_TEST_ELF   := $(BUILD_DIR)/user_blk_test.elf
USER_JOURNAL_TEST_ELF := $(BUILD_DIR)/user_journal_test.elf
USER_VTRACE_ELF     := $(BUILD_DIR)/user_vtrace.elf
USER_SCHED_TEST_ELF := $(BUILD_DIR)/user_sched_test.elf
USER_QOS_TEST_ELF   := $(BUILD_DIR)/user_qos_test.elf
USER_URING_TEST_ELF := $(BUILD_DIR)/user_uring_test.elf
USER_REGRESS_TEST_ELF := $(BUILD_DIR)/user_regress_test.elf
USER_VPLAY_ELF      := $(BUILD_DIR)/user_vplay.elf
USER_SOUND_TEST_ELF := $(BUILD_DIR)/user_sound_test.elf
USER_VSOUNDD_ELF    := $(BUILD_DIR)/user_vsoundd.elf
USER_VSOUND_ELF     := $(BUILD_DIR)/user_vsound.elf
USER_VSOUND_TEST_ELF := $(BUILD_DIR)/user_vsound_test.elf
USER_SDL_AUDIO_TEST_ELF := $(BUILD_DIR)/user_sdl_audio_test.elf
USER_SIMD_TEST_ELF  := $(BUILD_DIR)/user_simd_test.elf
USER_VSETTINGS_ELF  := $(BUILD_DIR)/user_vsettings.elf
USER_VSYSCTL_ELF    := $(BUILD_DIR)/user_vsysctl.elf
USER_VSNTPD_ELF     := $(BUILD_DIR)/user_vsntpd.elf
USER_SYSCTL_TEST_ELF := $(BUILD_DIR)/user_sysctl_test.elf
USER_SETTINGS_TEST_ELF := $(BUILD_DIR)/user_settings_test.elf
USER_KEYMAP_TEST_ELF := $(BUILD_DIR)/user_keymap_test.elf
KEYMAPS_SRC := $(wildcard $(USER_DIR)/display/keymaps/*.map)
USER_VFILES_ELF     := $(BUILD_DIR)/user_vfiles.elf
USER_VPREFS_ELF     := $(BUILD_DIR)/user_vprefs.elf
USER_VLAUNCHPAD_ELF := $(BUILD_DIR)/user_vlaunchpad.elf
USER_PREFS_BACKEND_TEST_ELF := $(BUILD_DIR)/user_prefs_backend_test.elf
USER_PREFS_SMOKE_TEST_ELF := $(BUILD_DIR)/user_prefs_smoke_test.elf
USER_ANIM_TEST_ELF  := $(BUILD_DIR)/user_anim_test.elf
USER_TEXT_TEST_ELF  := $(BUILD_DIR)/user_text_test.elf
USER_I18N_TEST_ELF  := $(BUILD_DIR)/user_i18n_test.elf
USER_HTTPS_TEST_ELF := $(BUILD_DIR)/user_https_test.elf
USER_WS_TEST_ELF    := $(BUILD_DIR)/user_ws_test.elf
# vLang's protoc plugin (host), and what it generates for the guest's tests (needs protoc on the host)
PROTOC_GEN_VLANG     = $(VLANG_DIR)/protoc-gen-vlang
CHAT_PB             := $(BUILD_DIR)/gen/chat_pb.vl
TEST_TLS_STAMP      := build/test-tls/cert.pem
USER_VECTOR_TEST_ELF := $(BUILD_DIR)/user_vector_test.elf
USER_VLANG_SIMD_TEST_ELF := $(BUILD_DIR)/user_vlang_simd_test.elf
USER_VEDIT_ELF      := $(BUILD_DIR)/user_vedit.elf
USER_VMON_ELF       := $(BUILD_DIR)/user_vmon.elf
USER_VSESSION_ELF   := $(BUILD_DIR)/user_vsession.elf
USER_SESSION_TEST_ELF := $(BUILD_DIR)/user_session_test.elf
TZDATA_STAMP        := build/zoneinfo/UTC
WALLPAPERS_STAMP    := build/wallpapers/dusk.ppm
SOUNDS_STAMP        := build/sounds/alert.wav
USER_DOAS_ELF       := $(BUILD_DIR)/user_doas.elf
USER_DROPBEAR_ELF   := $(BUILD_DIR)/user_dropbear.elf
TERMINFO_STAMP      := build/terminfo/x/xterm-256color
USER_BASH_ELF       := $(BUILD_DIR)/user_bash.elf
USER_FISH_ELF       := $(BUILD_DIR)/fish-bin/fish
# Rust: the targets that toolchain/vos-cargo builds for, and std's checks (user/apps/rust_test)
RUST_TARGET_DEPS     = toolchain/vos-cargo $(wildcard toolchain/rust/*.json) $(LIBCXX_LIB) $(LIBATOMIC_LIB)
USER_RUST_TEST_ELF  := $(BUILD_DIR)/user_rust_test.elf
# rustc, cargo, and std that run on vOS, with the vOS target as the host (toolchain/build_rustc.sh,
# an hour or two the first time). RUST_NATIVE=0 leaves them out of the image.
RUST_NATIVE ?= 1
RUSTC_STAMP         := $(BUILD_DIR)/rust-root/bin/rustc
ifeq ($(RUST_NATIVE),1)
RUST_NATIVE_DEPS    := $(RUSTC_STAMP)
RUST_NATIVE_FILES   := --tree /usr=$(BUILD_DIR)/rust-root --tree /usr/share/vos/rust_demo=$(USER_DIR)/apps/rust_demo
DISK_SIZE_MB        ?= 1536
else
DISK_SIZE_MB        ?= 768
endif
USER_VIM_ELF        := $(BUILD_DIR)/vim-bin/vim
USER_TOOLS_STAMP    := $(BUILD_DIR)/tools-bin/htop
USER_DEBUG_STAMP    := $(BUILD_DIR)/debug-bin/gdb
CLANG_STAMP         := $(BUILD_DIR)/clang-root/bin/clang
CLANG_PCH_STAMP     := $(BUILD_DIR)/clang-pch/vos_std.hpp.pch
USER_VLANG_HELLO_ELF  := $(BUILD_DIR)/user_vlang_hello.elf
USER_VLANG_TOOL_ELF := $(BUILD_DIR)/user_vlang_tool.elf
USER_TOUCH_ELF      := $(BUILD_DIR)/user_touch.elf
USER_CP_ELF         := $(BUILD_DIR)/user_cp.elf
USER_NL_ELF         := $(BUILD_DIR)/user_nl.elf
USER_SORT_ELF       := $(BUILD_DIR)/user_sort.elf
USER_FIND_ELF       := $(BUILD_DIR)/user_find.elf
USER_HEXDUMP_ELF    := $(BUILD_DIR)/user_hexdump.elf
USER_CALC_ELF       := $(BUILD_DIR)/user_calc.elf
# vLang commands that replace their BusyBox counterparts in /bin
VLANG_COMMANDS      := cat cp df du find grep head ls ln mkdir mv rm sort tail tee tree uniq wc
VLANG_COMMAND_ELFS  := $(VLANG_COMMANDS:%=$(BUILD_DIR)/user_%.elf)
USER_VLANGC_ELF     := $(BUILD_DIR)/user_vlangc.elf
USER_LLC_ELF        := $(BUILD_DIR)/user_llc.elf
USER_LLD_ELF        := $(BUILD_DIR)/user_lld.elf
USER_VSH_ELF        := $(BUILD_DIR)/user_vsh.elf
USER_BUSYBOX_ELF    := $(BUILD_DIR)/user_busybox.elf
USER_BOOT_TEST_ELF  := $(BUILD_DIR)/user_boot_test.elf
USER_ETC            := $(shell find $(USER_DIR)/etc $(USER_DIR)/root -type f -not -name .DS_Store)

MUSL_LIBC    := $(SYSROOT)/usr/lib/libc.a
BUILTINS_LIB := $(SYSROOT)/usr/lib/libclang_rt.builtins.a
LIBCXX_LIB   := $(SYSROOT)/usr/lib/libc++.a
LIBATOMIC_LIB := $(SYSROOT)/usr/lib/libatomic.a
MIMALLOC_OBJ := $(SYSROOT)/usr/lib/mimalloc.o
LLVM_CORE_LIB := $(SYSROOT)/usr/llvm/lib/libLLVMCore.a
VLANGRT_LIB  := $(SYSROOT)/usr/lib/libvlangrt.a

# vLang is developed alongside vOS, so its compiler and runtime are rebuilt when they change.
export VLANG_DIR ?= $(abspath ../vLang)
VLANGC             := $(VLANG_DIR)/vlangc
VLANG_COMPILER_SRC := $(wildcard $(VLANG_DIR)/src/* $(VLANG_DIR)/include/*)
VLANG_RUNTIME_SRC  := $(wildcard $(VLANG_DIR)/runtime/*)

VOS_CC    := ./toolchain/vos-cc
VOS_CXX   := ./toolchain/vos-cxx
VLANG_VOS := ./toolchain/vlang-vos

# Override GNU Make's built-in default `CC = cc` (Apple Clang lacks RISC-V target),
# while still allowing explicit `make CC=...` overrides from the command line or environment.
# This machine's settings (vos.conf.example): LLVM_BIN and LLD_BIN here, the mirrors in the build
# scripts, which read the file themselves (toolchain/arch.sh).
-include vos.conf
ifeq ($(origin CC),default)
CC := $(shell if [ -n "$(LLVM_BIN)" ]; then echo $(LLVM_BIN)/clang; elif [ -x /opt/homebrew/opt/llvm/bin/clang ]; then echo /opt/homebrew/opt/llvm/bin/clang; else echo clang; fi)
endif

# Set SKIP_CONFORMANCE=1 to omit external musl libc-test and Open POSIX Test Suite downloads.
SKIP_CONFORMANCE ?= 0
LLVM_BIN_DIR := $(if $(findstring /,$(CC)),$(dir $(CC)),)
LD_LLD ?= $(shell if [ -n "$(LLD_BIN)" ]; then echo $(LLD_BIN); elif [ -x /opt/homebrew/opt/lld/bin/ld.lld ]; then echo /opt/homebrew/opt/lld/bin/ld.lld; elif [ -x /opt/homebrew/opt/llvm/bin/ld.lld ]; then echo /opt/homebrew/opt/llvm/bin/ld.lld; else echo ld.lld; fi)
OBJCOPY ?= $(shell if [ -n "$(LLVM_BIN_DIR)" ] && [ -x "$(LLVM_BIN_DIR)llvm-objcopy" ]; then echo "$(LLVM_BIN_DIR)llvm-objcopy"; else echo llvm-objcopy; fi)
LLVM_AR ?= $(shell if [ -n "$(LLVM_BIN_DIR)" ] && [ -x "$(LLVM_BIN_DIR)llvm-ar" ]; then echo "$(LLVM_BIN_DIR)llvm-ar"; else echo llvm-ar; fi)
ifneq ($(SKIP_CONFORMANCE),1)
CONFORM_STAMPS := $(LIBC_TEST_STAMP) $(POSIX_TEST_STAMP)
CONFORM_VFS_ARGS := --tree /usr/vos/libc-test=$(BUILD_DIR)/libc-test --tree /usr/vos/posix-test=$(BUILD_DIR)/posix-test
else
CONFORM_STAMPS :=
CONFORM_VFS_ARGS :=
endif

ifeq ($(ARCH),aarch64)
QEMU ?= qemu-system-aarch64
# The kernel never touches FP/SIMD registers, so user state stays live across traps.
TARGET_FLAGS := --target=aarch64-unknown-none-elf -mgeneral-regs-only -mno-outline-atomics
USER_TARGET  := --target=aarch64-unknown-linux-musl -mno-outline-atomics
else
QEMU ?= qemu-system-riscv64
TARGET_FLAGS := --target=riscv64 -march=rv64imac -mabi=lp64 -mcmodel=medany
USER_TARGET  := --target=riscv64-unknown-linux-musl -march=rv64gc -mabi=lp64d
endif
# musl's dynamic linker, which is also its libc.so
LDSO := /lib/ld-musl-$(ARCH).so.1

COMMON_FLAGS := -std=c11 -O2 -g3 -Wall -Wextra -Werror $(TARGET_FLAGS) \
                -ffreestanding -nostdlib

KERNEL_CFLAGS := $(COMMON_FLAGS) -MMD -MP -I$(KERNEL_DIR)/include -I$(ARCH_DIR)
USER_CFLAGS   := $(COMMON_FLAGS) -I$(USER_DIR)/include
LDFLAGS       := -T $(LINKER_LD) -Map=$(KERNEL_MAP)
# These are the kernel's. When the shell has its own CFLAGS or LDFLAGS, make would export these
# in their place to every script below, which build user programs with other flags
unexport CFLAGS CPPFLAGS CXXFLAGS LDFLAGS

ARCH_C_SRCS_riscv64 := \
	$(ARCH_DIR)/entry.c \
	$(ARCH_DIR)/cpu.c \
	$(ARCH_DIR)/sbi.c \
	$(ARCH_DIR)/plic.c \
	$(ARCH_DIR)/signal.c \
	$(ARCH_DIR)/ptrace.c \
	$(KERNEL_DIR)/drivers/uart_ns16550.c

ARCH_C_SRCS_aarch64 := \
	$(ARCH_DIR)/cpu.c \
	$(ARCH_DIR)/entry.c \
	$(ARCH_DIR)/gic.c \
	$(ARCH_DIR)/platform.c \
	$(ARCH_DIR)/signal.c \
	$(ARCH_DIR)/ptrace.c \
	$(KERNEL_DIR)/drivers/uart_pl011.c

KERNEL_C_SRCS := \
	$(ARCH_C_SRCS_$(ARCH)) \
	$(KERNEL_DIR)/core/kernel.c \
	$(KERNEL_DIR)/core/trap.c \
	$(KERNEL_DIR)/core/common.c \
	$(KERNEL_DIR)/core/fdt.c \
	$(KERNEL_DIR)/core/smp.c \
	$(KERNEL_DIR)/core/random.c \
	$(KERNEL_DIR)/core/syscall.c \
	$(KERNEL_DIR)/core/trace.c \
	$(KERNEL_DIR)/core/vlang_glue.c \
	$(KERNEL_DIR)/mm/pmm.c \
	$(KERNEL_DIR)/mm/vmm.c \
	$(KERNEL_DIR)/mm/asid.c \
	$(KERNEL_DIR)/mm/vma.c \
	$(KERNEL_DIR)/mm/swap.c \
	$(KERNEL_DIR)/mm/kheap.c \
	$(KERNEL_DIR)/mm/kfence.c \
	$(KERNEL_DIR)/mm/ubsan.c \
	$(KERNEL_DIR)/mm/ssp.c \
	$(KERNEL_DIR)/mm/kasan.c \
	$(KERNEL_DIR)/mm/kcov.c \
	$(KERNEL_DIR)/mm/sanitizer_test.c \
	$(KERNEL_DIR)/proc/proc.c \
	$(KERNEL_DIR)/proc/sched.c \
	$(KERNEL_DIR)/proc/signal.c \
	$(KERNEL_DIR)/proc/ptrace.c \
	$(KERNEL_DIR)/proc/ipc.c \
	$(KERNEL_DIR)/proc/timer.c \
	$(KERNEL_DIR)/proc/port.c \
	$(KERNEL_DIR)/proc/workqueue.c \
	$(KERNEL_DIR)/proc/elf.c \
	$(KERNEL_DIR)/fs/vfs.c \
	$(KERNEL_DIR)/fs/vfs_disk.c \
	$(KERNEL_DIR)/fs/tmpfs.c \
	$(KERNEL_DIR)/fs/devfs.c \
	$(KERNEL_DIR)/fs/procfs.c \
	$(KERNEL_DIR)/fs/pipe.c \
	$(KERNEL_DIR)/fs/eventfd.c \
	$(KERNEL_DIR)/fs/epoll.c \
	$(KERNEL_DIR)/fs/io_uring.c \
	$(KERNEL_DIR)/fs/lock.c \
	$(KERNEL_DIR)/fs/inotify.c \
	$(KERNEL_DIR)/fs/mqueue.c \
	$(KERNEL_DIR)/drivers/tty.c \
	$(KERNEL_DIR)/drivers/pty.c \
	$(KERNEL_DIR)/drivers/virtio_blk.c \
	$(KERNEL_DIR)/drivers/blk.c \
	$(KERNEL_DIR)/drivers/virtio_net.c \
	$(KERNEL_DIR)/drivers/virtio_mmio.c \
	$(KERNEL_DIR)/drivers/udrv.c \
	$(KERNEL_DIR)/drivers/virtio_gpu.c \
	$(KERNEL_DIR)/drivers/virtio_gpu_3d.c \
	$(KERNEL_DIR)/drivers/virtio_input.c \
	$(KERNEL_DIR)/drivers/virtio_snd.c \
	$(KERNEL_DIR)/net/net.c \
	$(KERNEL_DIR)/net/socket.c \
	$(KERNEL_DIR)/net/unix.c

KERNEL_OBJS := $(patsubst $(KERNEL_DIR)/%.c,$(BUILD_DIR)/kernel/%.o,$(KERNEL_C_SRCS))

# Kernel code in freestanding vLang (kernel/vl, Phase 29 item 5): the host vlangc turns each file
# into LLVM IR for the kernel's target, and clang compiles that with the kernel's target flags. The
# vLang core runtime (reference counting, strings, containers, f-strings) is built from the vLang
# repository with the same flags and no thread-local storage. Every kernel variant links the same
# objects: vLang code checks its own indexes and nil accesses, so it is not instrumented.
ifeq ($(ARCH),aarch64)
KERNEL_VL_TRIPLE := aarch64-unknown-none-elf
else
KERNEL_VL_TRIPLE := riscv64-unknown-unknown
endif
KERNEL_VL_SRCS    := $(wildcard $(KERNEL_DIR)/vl/*.vl)
KERNEL_VL_OBJS    := $(patsubst $(KERNEL_DIR)/vl/%.vl,$(BUILD_DIR)/kernel/vl/%.o,$(KERNEL_VL_SRCS))
KERNEL_VLRT_OBJS  := $(patsubst %,$(BUILD_DIR)/kernel/vlrt/vlang_%.o,rc string vector deque map)
KERNEL_VLANG_OBJS := $(KERNEL_VL_OBJS) $(KERNEL_VLRT_OBJS)

USER_ELFS := \
	$(USER_INIT_ELF) \
	$(USER_VITRA_TEST_ELF) \
	$(USER_VITRA_CUBE_ELF) \
	$(USER_VITRA_CUBE_VL_ELF) \
	$(USER_VITRA_OBJ_ELF) \
	$(USER_VITRA_SHOWCASE_ELF) \
	$(USER_VITRA_TUNNEL_ELF) \
	$(USER_VSLC_ELF) \
	$(USER_VITRA_VSL_TEST_ELF) \
	$(USER_VITRA_GPU_TEST_ELF) \
	$(VITRA_KNOT_OBJ) \
	$(VITRA_KNOT_GLB) \
	$(USER_FISH_ELF) \
	$(USER_RUST_TEST_ELF) \
	$(USER_VIM_ELF) \
	$(USER_TOOLS_STAMP) \
	$(USER_DEBUG_STAMP) \
	$(CLANG_STAMP) \
	$(CLANG_PCH_STAMP) \
	$(USER_BOOT_TEST_ELF) \
	$(USER_HELLO_ELF) \
	$(USER_MUSL_TEST_ELF) \
	$(USER_CPP_TEST_ELF) \
	$(USER_SMP_TEST_ELF) \
	$(USER_NET_TEST_ELF) \
	$(USER_POSIX_TEST_ELF) \
	$(USER_KERNEL_TEST_ELF) \
	$(SHARED_STAMP) \
	$(USER_DYN_LIB) \
	$(USER_DYN_TEST_ELF) \
	$(USER_FS_TEST_ELF) \
	$(USER_CLONE_TEST_ELF) \
	$(USER_TIMER_TEST_ELF) \
	$(USER_MM_TEST_ELF) \
	$(USER_FBTEST_ELF) \
	$(USER_SDL_DEMO_ELF) \
	$(USER_VDISPLAY_ELF) \
	$(USER_WSDEMO_ELF) \
	$(USER_IMDEMO_ELF) \
	$(USER_WSHELLO_ELF) \
	$(USER_VTERM_ELF) \
	$(USER_VSHELL_ELF) \
	$(USER_VCLOCK_ELF) \
	$(USER_VLENS_ELF) \
	$(USER_VOPEN_ELF) \
	$(USER_VTRASH_ELF) \
	$(USER_VNOTIFY_ELF) \
	$(USER_VISOR_TEST_ELF) \
	$(USER_KIT_TEST_ELF) \
	$(USER_UI_TEST_ELF) \
	$(USER_SCENE_TEST_ELF) \
	$(USER_TODO_ELF) \
	$(USER_KITDEMO_ELF) \
	$(USER_VISOR_HELLO_ELF) \
	$(USER_VGREETER_ELF) \
	$(USER_VVIEW_ELF) \
	$(FONTS_STAMP) \
	$(USER_PTY_TEST_ELF) \
	$(USER_UNIX_TEST_ELF) \
	$(CONFORM_STAMPS) \
	$(USER_DNS_TEST_ELF) \
	$(USER_VPROF_ELF) \
	$(USER_KCOV_TEST_ELF) \
	$(USER_ASID_TEST_ELF) \
	$(USER_HUGE_TEST_ELF) \
	$(USER_OOM_TEST_ELF) \
	$(USER_SWAP_TEST_ELF) \
	$(USER_CAP_TEST_ELF) \
	$(USER_PORT_TEST_ELF) \
	$(USER_VRNGD_ELF) \
	$(USER_DRV_TEST_ELF) \
	$(USER_LAUNCHD_ELF) \
	$(USER_LAUNCHD_TEST_ELF) \
	$(USER_GENCAT_ELF) \
	$(USER_WQ_TEST_ELF) \
	$(USER_POOL_TEST_ELF) \
	$(USER_GPU3D_TEST_ELF) \
	$(USER_BLK_TEST_ELF) \
	$(USER_JOURNAL_TEST_ELF) \
	$(USER_VTRACE_ELF) \
	$(USER_SCHED_TEST_ELF) \
	$(USER_QOS_TEST_ELF) \
	$(USER_URING_TEST_ELF) \
	$(USER_REGRESS_TEST_ELF) \
	$(USER_VPLAY_ELF) \
	$(USER_SOUND_TEST_ELF) \
	$(USER_VSOUNDD_ELF) \
	$(USER_VSOUND_ELF) \
	$(USER_VSOUND_TEST_ELF) \
	$(USER_SDL_AUDIO_TEST_ELF) \
	$(USER_SIMD_TEST_ELF) \
	$(USER_VSETTINGS_ELF) \
	$(USER_VSYSCTL_ELF) \
	$(USER_VSNTPD_ELF) \
	$(USER_SYSCTL_TEST_ELF) \
	$(USER_SETTINGS_TEST_ELF) \
	$(USER_KEYMAP_TEST_ELF) \
	$(USER_VFILES_ELF) \
	$(USER_VPREFS_ELF) \
	$(USER_VLAUNCHPAD_ELF) \
	$(USER_PREFS_BACKEND_TEST_ELF) \
	$(USER_PREFS_SMOKE_TEST_ELF) \
	$(USER_ANIM_TEST_ELF) \
	$(USER_TEXT_TEST_ELF) \
	$(USER_I18N_TEST_ELF) \
	$(USER_HTTPS_TEST_ELF) \
	$(USER_WS_TEST_ELF) \
	$(USER_VECTOR_TEST_ELF) \
	$(USER_VLANG_SIMD_TEST_ELF) \
	$(USER_VEDIT_ELF) \
	$(USER_VMON_ELF) \
	$(USER_VSESSION_ELF) \
	$(USER_SESSION_TEST_ELF) \
	$(TZDATA_STAMP) \
	$(WALLPAPERS_STAMP) \
	$(SOUNDS_STAMP) \
	$(USER_DOAS_ELF) \
	$(USER_DROPBEAR_ELF) \
	$(TERMINFO_STAMP) \
	$(USER_BASH_ELF) \
	$(POSIX_C_ELFS) \
	$(POSIX_TOOLS_STAMP) \
	$(USER_VLANG_HELLO_ELF) \
	$(USER_VLANG_TOOL_ELF) \
	$(USER_TOUCH_ELF) \
	$(USER_CP_ELF) \
	$(USER_NL_ELF) \
	$(USER_SORT_ELF) \
	$(VLANG_COMMAND_ELFS) \
	$(BUILD_DIR)/user_os_test.elf \
	$(USER_FIND_ELF) \
	$(USER_HEXDUMP_ELF) \
	$(USER_CALC_ELF) \
	$(USER_VLANGC_ELF) \
	$(USER_LLC_ELF) \
	$(USER_LLD_ELF) \
	$(USER_VSH_ELF) \
	$(USER_BUSYBOX_ELF)

# `ssh -p 2222 root@localhost` reaches dropbear while `make run` is running. telnetd listens on the
# guest's loopback address only (`telnet 127.0.0.1` inside vOS), so it is not forwarded.
SSH_PORT ?= 2222
# Harts and memory for `make run`; the kernel supports up to 8 harts and uses up to 4 GiB.
SMP ?= 2
# The desktop (frosted panels, full-screen Launchpad, fonts) wants more than 512M
MEM ?= 1G
QEMU_DEVICES := -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                -device virtio-blk-device,drive=hd0 \
                -netdev user,id=net0,hostfwd=tcp:127.0.0.1:$(SSH_PORT)-:22 \
                -device virtio-net-device,netdev=net0 \
                -device virtio-rng-device
ifeq ($(ARCH),aarch64)
# On an Apple Silicon host, run at native speed under the Hypervisor framework.
ACCEL ?= $(shell [ "$$(uname -sm)" = "Darwin arm64" ] && echo hvf || echo tcg)
QEMU_CPU := $(if $(filter hvf kvm,$(ACCEL)),host,cortex-a76)
QEMU_FLAGS := -machine virt,gic-version=3 -accel $(ACCEL) -cpu $(QEMU_CPU) -smp $(SMP) -m $(MEM) \
              -nographic --no-reboot $(QEMU_DEVICES) -kernel $(KERNEL_IMG)
QEMU_KERNEL := $(KERNEL_IMG)
else
QEMU_FLAGS := -machine virt -cpu rv64,v=true -smp $(SMP) -m $(MEM) -bios default -nographic --no-reboot \
              $(QEMU_DEVICES) -kernel $(KERNEL_ELF)
QEMU_KERNEL := $(KERNEL_ELF)
endif

.PHONY: all kernel kernel-san kernel-kasan disk bringup musl libcxx llvm vlangrt objs run run-gui test clean distclean doctor

all: kernel disk

# The host programs the build runs, one line for each that is missing, and the networks it
# downloads from (toolchain/check_prereqs.sh)
doctor:
	@./toolchain/check_prereqs.sh

kernel: $(QEMU_KERNEL)

# Sanitizer kernel variant (Phase 24 step 1): KFENCE + UBSAN + stack protector + kcov.
KERNEL_SAN_ELF := $(BUILD_DIR)/kernel-san.elf
KERNEL_SAN_IMG := $(BUILD_DIR)/kernel-san.img
KERNEL_SAN_MAP := $(BUILD_DIR)/kernel-san.map
QEMU_KERNEL_SAN := $(if $(filter aarch64,$(ARCH)),$(KERNEL_SAN_IMG),$(KERNEL_SAN_ELF))
KERNEL_SAN_OBJS := $(patsubst $(KERNEL_DIR)/%.c,$(BUILD_DIR)/kernel-san/%.o,$(KERNEL_C_SRCS))
KERNEL_SAN_DEFS := -DCONFIG_KFENCE=1 -DCONFIG_UBSAN=1 -DCONFIG_SSP=1 -DCONFIG_KCOV=1
KERNEL_SAN_NOINSTR := \
	$(KERNEL_DIR)/mm/kfence.c \
	$(KERNEL_DIR)/mm/ubsan.c \
	$(KERNEL_DIR)/mm/ssp.c \
	$(KERNEL_DIR)/mm/kasan.c \
	$(KERNEL_DIR)/mm/kcov.c \
	$(KERNEL_DIR)/mm/asid.c \
	$(ARCH_DIR)/cpu.c \
	$(ARCH_DIR)/entry.c \
	$(KERNEL_DIR)/core/common.c \
	$(KERNEL_DIR)/core/smp.c
KERNEL_SAN_INSTR_FLAGS := -fstack-protector-strong -fsanitize=undefined -fno-sanitize=function -fno-sanitize=vptr -fsanitize-recover=undefined -fsanitize-coverage=trace-pc
KERNEL_SAN_NOINSTR_FLAGS := -fno-stack-protector -fno-sanitize=undefined -fno-sanitize-coverage=trace-pc

kernel-san: $(QEMU_KERNEL_SAN)

# KASAN kernel variant (Phase 24 step 1b): shadow memory + heap red zones + quarantine + UBSAN + SSP.
KERNEL_KASAN_ELF := $(BUILD_DIR)/kernel-kasan.elf
KERNEL_KASAN_IMG := $(BUILD_DIR)/kernel-kasan.img
KERNEL_KASAN_MAP := $(BUILD_DIR)/kernel-kasan.map
QEMU_KERNEL_KASAN := $(if $(filter aarch64,$(ARCH)),$(KERNEL_KASAN_IMG),$(KERNEL_KASAN_ELF))
KERNEL_KASAN_OBJS := $(patsubst $(KERNEL_DIR)/%.c,$(BUILD_DIR)/kernel-kasan/%.o,$(KERNEL_C_SRCS))
KERNEL_KASAN_DEFS := -DCONFIG_KASAN=1 -DCONFIG_UBSAN=1 -DCONFIG_SSP=1
KERNEL_KASAN_NOINSTR := \
	$(KERNEL_DIR)/mm/kfence.c \
	$(KERNEL_DIR)/mm/ubsan.c \
	$(KERNEL_DIR)/mm/ssp.c \
	$(KERNEL_DIR)/mm/kasan.c \
	$(KERNEL_DIR)/mm/kcov.c \
	$(KERNEL_DIR)/mm/kheap.c \
	$(KERNEL_DIR)/mm/pmm.c \
	$(KERNEL_DIR)/mm/vmm.c \
	$(KERNEL_DIR)/mm/asid.c \
	$(ARCH_DIR)/cpu.c \
	$(ARCH_DIR)/entry.c \
	$(KERNEL_DIR)/core/common.c \
	$(KERNEL_DIR)/core/smp.c \
	$(KERNEL_DIR)/core/kernel.c
KERNEL_KASAN_INSTR_FLAGS := -fstack-protector-strong -fsanitize=undefined -fno-sanitize=function -fno-sanitize=vptr -fsanitize-recover=undefined -fsanitize=kernel-address -mllvm -asan-instrumentation-with-call-threshold=0 -mllvm -asan-stack=0 -mllvm -asan-globals=0
KERNEL_KASAN_NOINSTR_FLAGS := -fno-stack-protector -fno-sanitize=undefined -fno-sanitize=kernel-address

kernel-kasan: $(QEMU_KERNEL_KASAN)

disk: $(DISK_IMG)

musl: $(MUSL_LIBC) $(BUILTINS_LIB)

libcxx: $(LIBCXX_LIB)

llvm: $(LLVM_CORE_LIB)

vlangrt: $(VLANGRT_LIB)

objs: $(KERNEL_OBJS)

$(MUSL_LIBC): toolchain/build_musl.sh $(wildcard toolchain/musl-patches/*.patch)
	./toolchain/build_musl.sh

$(BUILTINS_LIB): $(MUSL_LIBC) toolchain/build_builtins.sh
	./toolchain/build_builtins.sh

$(LIBCXX_LIB): $(MUSL_LIBC) $(BUILTINS_LIB) toolchain/build_libcxx.sh
	./toolchain/build_libcxx.sh

$(LIBATOMIC_LIB): $(BUILTINS_LIB) toolchain/build_libatomic.sh
	./toolchain/build_libatomic.sh

$(MIMALLOC_OBJ): $(MUSL_LIBC) toolchain/build_mimalloc.sh
	./toolchain/build_mimalloc.sh

# mimalloc for other programs (Phase 28 R2, docs/mimalloc.md). MALLOC=mimalloc links it into
# every first-party C and C++ program in place of musl's malloc (relink with make -B after
# changing it); the programs in MIMALLOC_PROGRAMS get it either way. The image also carries
# /usr/lib/libmimalloc.a and libmimalloc.so for programs built on vOS (-lmimalloc, or LD_PRELOAD
# for a dynamically linked one).
MALLOC ?= musl
MIMALLOC_PROGRAMS ?= $(USER_VLANGC_ELF)
ifeq ($(MALLOC),mimalloc)
export VOS_MALLOC := mimalloc
endif
$(MIMALLOC_PROGRAMS): export VOS_MALLOC := mimalloc
$(MIMALLOC_PROGRAMS): | $(MIMALLOC_OBJ)
MIMALLOC_SRC := build/third_party/mimalloc-2.1.7
MIMALLOC_A   := $(BUILD_DIR)/libmimalloc.a
MIMALLOC_SO  := $(BUILD_DIR)/libmimalloc.so
$(MIMALLOC_A): $(MIMALLOC_OBJ)
	$(LLVM_AR) rcs $@ $<
$(MIMALLOC_SO): $(MIMALLOC_OBJ) $(SHARED_STAMP)
	./toolchain/vos-cc -c -O2 -fPIC -DMI_OVERRIDE=1 -DMI_MALLOC_OVERRIDE=1 -DMI_DEBUG=0 -Wno-attribute-alias \
		-I$(MIMALLOC_SRC)/include -I$(MIMALLOC_SRC)/src $(MIMALLOC_SRC)/src/static.c -o $(@:.so=.pic.o)
	$(DYN_CC) -shared -Wl,-soname,libmimalloc.so $(@:.so=.pic.o) -L$(SHARED_LIBS) -lc $(BUILTINS_LIB) -o $@

# llc, lld, clang, and the LLVM libraries the native vlangc links come from one LLVM build tree.
LLVM_STAMP := $(BUILD_DIR)/llvm-tree.stamp
$(LLVM_STAMP): toolchain/build_llvm_tree.sh $(LIBCXX_LIB) $(MIMALLOC_OBJ)
	./toolchain/build_llvm_tree.sh
	touch $@

$(LLVM_CORE_LIB) $(USER_LLC_ELF) $(USER_LLD_ELF) $(CLANG_STAMP): $(LLVM_STAMP)
	touch $@

$(CLANG_PCH_STAMP): toolchain/build_libcxx_pch.sh toolchain/vos_std.hpp $(CLANG_STAMP)
	./toolchain/build_libcxx_pch.sh

$(VLANGC): $(VLANG_COMPILER_SRC)
	env -u CFLAGS -u CXXFLAGS -u LDFLAGS -u MAKEFLAGS -u MFLAGS $(MAKE) -C $(VLANG_DIR) vlangc

$(VLANGRT_LIB): $(MUSL_LIBC) $(BUILTINS_LIB) $(VLANG_RUNTIME_SRC) toolchain/build_vlangrt.sh
	./toolchain/build_vlangrt.sh

$(BUILD_DIR)/user/boot_test.o: $(USER_DIR)/apps/boot_test.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/user/hello.o: $(USER_DIR)/apps/hello.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BOOT_TEST_ELF): $(BUILD_DIR)/user/boot_test.o $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) -T $(USER_LD) -o $@ $<

$(USER_HELLO_ELF): $(BUILD_DIR)/user/hello.o $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) -T $(USER_LD) -o $@ $<

$(USER_INIT_ELF): $(USER_DIR)/apps/init.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_BUSYBOX_ELF): toolchain/build_busybox.sh toolchain/busybox.config $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_busybox.sh $@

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

$(SHARED_STAMP): toolchain/build_shared_libs.sh $(MUSL_LIBC) $(LIBCXX_LIB)
	./toolchain/build_shared_libs.sh

# Linked like on Linux: position-independent, with the dynamic linker as the interpreter.
DYN_CC = $(CC) $(USER_TARGET) -nostdinc \
	-isystem $(SYSROOT)/usr/include --ld-path=$(LD_LLD) -nostdlib

$(USER_DYN_LIB): $(USER_DIR)/apps/dyn_lib.c $(SHARED_STAMP)
	$(DYN_CC) -O2 -fPIC -shared -Wl,-soname,libdyntest.so $< -L$(SHARED_LIBS) -lc -o $@

$(USER_DYN_TEST_ELF): $(USER_DIR)/apps/dyn_test.c $(USER_DYN_LIB)
	$(DYN_CC) -std=c11 -O2 -Wall -Wextra -Werror -fPIE -pie -Wl,--dynamic-linker=$(LDSO) \
		$(SYSROOT)/usr/lib/Scrt1.o $(SYSROOT)/usr/lib/crti.o $< $(USER_DYN_LIB) -L$(SHARED_LIBS) -lc \
		$(SYSROOT)/usr/lib/libclang_rt.builtins.a $(SYSROOT)/usr/lib/crtn.o -o $@

$(USER_PTY_TEST_ELF): $(USER_DIR)/apps/pty_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(LIBC_TEST_STAMP): toolchain/build_libc_test.sh $(MUSL_LIBC) $(BUILTINS_LIB) $(SHARED_STAMP)
	./toolchain/build_libc_test.sh

$(POSIX_TEST_STAMP): toolchain/build_posix_test.sh toolchain/posix-test-expected.txt $(SHARED_STAMP)
	./toolchain/build_posix_test.sh

$(TERMINFO_STAMP): toolchain/build_terminfo.sh
	./toolchain/build_terminfo.sh

$(USER_DNS_TEST_ELF): $(USER_DIR)/apps/dns_test.c $(USER_BASH_ELF) $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror -I$(SYSROOT)/usr/include/ncurses $< -lncurses -o $@

$(USER_VPROF_ELF): $(USER_DIR)/apps/vprof.c $(USER_DIR)/include/vos_fb.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_KCOV_TEST_ELF): $(USER_DIR)/apps/kcov_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_ASID_TEST_ELF): $(USER_DIR)/apps/asid_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_HUGE_TEST_ELF): $(USER_DIR)/apps/huge_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_OOM_TEST_ELF): $(USER_DIR)/apps/oom_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_SWAP_TEST_ELF): $(USER_DIR)/apps/swap_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_CAP_TEST_ELF): $(USER_DIR)/apps/cap_test.c $(USER_DIR)/include/vos_cap.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(USER_PORT_TEST_ELF): $(USER_DIR)/apps/port_test.c $(USER_DIR)/include/vos_port.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

# User-space drivers (docs/drivers.md)
$(USER_VRNGD_ELF): $(USER_DIR)/apps/vrngd.c $(USER_DIR)/include/vos_drv.h $(USER_DIR)/include/vos_port.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(USER_DRV_TEST_ELF): $(USER_DIR)/apps/drv_test.c $(USER_DIR)/include/vos_drv.h $(USER_DIR)/include/vos_port.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(USER_LAUNCHD_ELF): $(USER_DIR)/apps/launchd.c $(USER_DIR)/include/vos_port.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(USER_GENCAT_ELF): $(USER_DIR)/apps/gencat.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/posix/%.elf: $(USER_DIR)/apps/posix/%.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

# m4, yacc, lex, file, the SCCS commands, cflow, tput, and tabs; tput and tabs build from the
# ncurses that build_bash.sh downloads
$(POSIX_TOOLS_STAMP): toolchain/build_posix_tools.sh $(USER_DIR)/apps/posix/liby.c $(USER_BASH_ELF) $(LIBCXX_LIB) \
		$(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_posix_tools.sh

$(USER_LAUNCHD_TEST_ELF): $(USER_DIR)/apps/launchd_test.c $(USER_DIR)/include/vos_port.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(USER_POOL_TEST_ELF): $(USER_DIR)/apps/pool_test.c $(USER_DIR)/include/vos_qos.h $(VLANGRT_LIB) $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -I$(USER_DIR)/include -I$(VLANG_DIR)/runtime $< -o $@ -lvlangrt -lm

$(USER_WQ_TEST_ELF): $(USER_DIR)/apps/wq_test.c $(USER_DIR)/include/vos_wq.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -I$(USER_DIR)/include $< -o $@

$(USER_GPU3D_TEST_ELF): $(USER_DIR)/apps/gpu3d_test.c $(USER_DIR)/include/vos_gpu.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(VOS_CAP_FFI_OBJ): $(USER_DIR)/apps/vos_cap_ffi.c $(USER_DIR)/include/vos_cap.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include -c $< -o $@

$(USER_BLK_TEST_ELF): $(USER_DIR)/apps/blk_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread $< -o $@

$(USER_JOURNAL_TEST_ELF): $(USER_DIR)/apps/journal_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread $< -o $@

$(USER_REGRESS_TEST_ELF): $(USER_DIR)/apps/regress_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@ -lpthread

$(USER_URING_TEST_ELF): $(USER_DIR)/apps/uring_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_SCHED_TEST_ELF): $(USER_DIR)/apps/sched_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_QOS_TEST_ELF): $(USER_DIR)/apps/qos_test.c $(USER_DIR)/include/vos_qos.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -I$(USER_DIR)/include $< -o $@

$(USER_VTRACE_ELF): $(USER_DIR)/apps/vtrace.c $(USER_DIR)/include/vos_trace.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(DSP_HEADER): $(USER_DIR)/include/vos_dsp.h $(MUSL_LIBC)
	@mkdir -p $(dir $@)
	cp $< $@

$(USER_VPLAY_ELF): $(USER_DIR)/apps/vplay.c $(DSP_HEADER) $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -lm -o $@

$(USER_SOUND_TEST_ELF): $(USER_DIR)/apps/sound_test.c $(DSP_HEADER) $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -lm -o $@

$(USER_VSOUNDD_ELF): $(USER_DIR)/apps/vsoundd.c $(DSP_HEADER) $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_VSOUND_ELF): $(USER_DIR)/apps/vsound.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_VSOUND_TEST_ELF): $(USER_DIR)/apps/vsound_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_SDL_AUDIO_TEST_ELF): $(USER_DIR)/apps/sdl_audio_test.c $(SDL_STAMP)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(SYSROOT)/usr/include/SDL2 $< \
		-L$(SYSROOT)/usr/lib -lSDL2 -lm -o $@

$(USER_SIMD_TEST_ELF): $(USER_DIR)/apps/simd_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -msimd -Wall -Wextra -Werror $< -o $@

$(USER_VSETTINGS_ELF): $(USER_DIR)/apps/vsettings.c $(DSP_HEADER) $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_VSYSCTL_ELF): $(USER_DIR)/apps/vsysctl.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_VSNTPD_ELF): $(USER_DIR)/apps/vsntpd.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_SYSCTL_TEST_ELF): $(USER_DIR)/apps/sysctl_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_SETTINGS_TEST_ELF): $(USER_DIR)/apps/settings_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_KEYMAP_TEST_ELF): $(USER_DIR)/apps/keymap_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_VFILES_ELF): $(USER_DIR)/apps/vfiles.vl $(VOS_CAP_FFI_OBJ) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display $(USER_DIR)/apps/vfiles.vl -o $@ $(VOS_CAP_FFI_OBJ) -lvosdisplay $(TEXT_LIBS) $(IMG_LIBS)

$(USER_VPREFS_ELF): $(USER_DIR)/apps/vprefs.vl $(PREFS_SRC) $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/apps/prefs -I $(USER_DIR)/visor -I $(USER_DIR)/display $(USER_DIR)/apps/vprefs.vl -o $@ -lvosdisplay $(TEXT_LIBS) $(IMG_LIBS)

$(USER_VLAUNCHPAD_ELF): $(USER_DIR)/apps/vlaunchpad.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $(USER_DIR)/apps/vlaunchpad.vl -o $@ -lvosdisplay $(TEXT_LIBS) $(IMG_LIBS)

# Desktop programs ship as bundles in /Applications (docs/bundles.md): Name.app/Info from
# user/bundles, the program in bin/ with a link to it in /usr/bin so it stays a command, and its
# icon in Resources/. Name:program:ELF
APP_BUNDLES := Files:vfiles:$(USER_VFILES_ELF) Terminal:vterm:$(USER_VTERM_ELF) \
	Clock:vclock:$(USER_VCLOCK_ELF) Preview:vview:$(USER_VVIEW_ELF) TextEdit:vedit:$(USER_VEDIT_ELF) \
	Settings:vprefs:$(USER_VPREFS_ELF) Monitor:vmon:$(USER_VMON_ELF) Lens:vlens:$(USER_VLENS_ELF) \
	Launchpad:vlaunchpad:$(USER_VLAUNCHPAD_ELF)
# Bundles of programs that stay where they are: bin/ holds a link to it. Name:program:path
LINKED_BUNDLES := SDLDemo:sdl_demo:/usr/vos/bin/sdl_demo Sprites:testsprite2:/usr/lib/sdl2-examples/testsprite2 \
	VitraCube:vitra_cube_vl:/usr/bin/vitra_cube_vl
bundle_part = $(word $(2),$(subst :, ,$(1)))
bundle_common = --file /Applications/$(1).app/Info=$(USER_DIR)/bundles/$(1).app/Info \
	--file /Applications/$(1).app/Resources/icon.vicon=$(USER_DIR)/share/icons/$(2).vicon
APP_BUNDLE_ARGS := $(foreach b,$(APP_BUNDLES),$(call bundle_common,$(call bundle_part,$(b),1),$(call bundle_part,$(b),2)) \
	--file /Applications/$(call bundle_part,$(b),1).app/bin/$(call bundle_part,$(b),2)=$(call bundle_part,$(b),3) \
	--symlink /usr/bin/$(call bundle_part,$(b),2)=/Applications/$(call bundle_part,$(b),1).app/bin/$(call bundle_part,$(b),2)) \
	$(foreach b,$(LINKED_BUNDLES),$(call bundle_common,$(call bundle_part,$(b),1),$(call bundle_part,$(b),2)) \
	--symlink /Applications/$(call bundle_part,$(b),1).app/bin/$(call bundle_part,$(b),2)=$(call bundle_part,$(b),3))
APP_BUNDLE_DEPS := $(foreach b,$(APP_BUNDLES) $(LINKED_BUNDLES),$(USER_DIR)/bundles/$(call bundle_part,$(b),1).app/Info)

$(USER_PREFS_BACKEND_TEST_ELF): $(USER_DIR)/apps/prefs_backend_test.vl $(USER_DIR)/apps/prefs/backend.vl $(USER_DIR)/display/proto.vl $(USER_DIR)/display/settings.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/apps/prefs -I $(USER_DIR)/display $(USER_DIR)/apps/prefs_backend_test.vl -o $@

$(USER_PREFS_SMOKE_TEST_ELF): $(USER_DIR)/apps/prefs_smoke_test.vl $(USER_DIR)/apps/prefs/backend.vl $(USER_DIR)/display/proto.vl $(USER_DIR)/display/settings.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/apps/prefs -I $(USER_DIR)/display $(USER_DIR)/apps/prefs_smoke_test.vl -o $@

$(USER_VLANG_SIMD_TEST_ELF): $(USER_DIR)/apps/vlang_simd_test.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $< -o $@

$(USER_VECTOR_TEST_ELF): $(USER_DIR)/apps/vector_test.vl $(DISPLAY_SRC) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display $(USER_DIR)/apps/vector_test.vl -o $@ -lm

$(USER_TEXT_TEST_ELF): $(USER_DIR)/apps/text_test.vl $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display $(USER_DIR)/apps/text_test.vl -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_I18N_TEST_ELF): $(USER_DIR)/apps/i18n_test.vl $(DISPLAY_SRC) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display $(USER_DIR)/apps/i18n_test.vl -o $@

$(USER_HTTPS_TEST_ELF): $(USER_DIR)/apps/https_test.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $(USER_DIR)/apps/https_test.vl -o $@ -lssl -lcrypto

$(PROTOC_GEN_VLANG): $(VLANG_DIR)/tools/protoc-gen-vlang/main.vl $(VLANGC)
	$(MAKE) -C $(VLANG_DIR) protoc-gen-vlang

$(CHAT_PB): $(USER_DIR)/share/test-tls/chat.proto $(PROTOC_GEN_VLANG)
	@mkdir -p $(dir $@)
	protoc --plugin=protoc-gen-vlang=$(PROTOC_GEN_VLANG) -I$(USER_DIR)/share/test-tls --vlang_out=$(dir $@) chat.proto

# The Betterfly2 client for Phase 35's acceptance, only with BF2_PROTO_DIR=<Betterfly2>/proto:
# its types are generated from that checkout's protos (docs/networking.md)
BF2_PROTO_DIR ?=
ifneq ($(BF2_PROTO_DIR),)
USER_BF2_CLIENT_ELF := $(BUILD_DIR)/user_bf2_client.elf
BF2_GEN             := $(BUILD_DIR)/gen/bf2
BF2_DISK_FILES      := --file /usr/vos/bin/bf2_client=$(USER_BF2_CLIENT_ELF)
$(BF2_GEN)/.stamp: $(PROTOC_GEN_VLANG) $(shell find $(BF2_PROTO_DIR) -name '*.proto')
	@mkdir -p $(BF2_GEN)
	cd $(BF2_PROTO_DIR) && protoc --plugin=protoc-gen-vlang=$(abspath $(PROTOC_GEN_VLANG)) -I. --vlang_out=$(abspath $(BF2_GEN)) $$(find . -name '*.proto' | sed 's|^\./||')
	touch $@
$(USER_BF2_CLIENT_ELF): $(USER_DIR)/apps/bf2_client.vl $(BF2_GEN)/.stamp $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(BF2_GEN) $(USER_DIR)/apps/bf2_client.vl -o $@ -lssl -lcrypto
endif
# A development server's self-signed certificate (the certificate only), for Betterfly2 clients to
# trust: BF2_CA=<Betterfly2>/services/dataForwardingService/certs/cert.pem
BF2_CA ?=
ifneq ($(BF2_CA),)
BF2_DISK_FILES      += --file /etc/betterfly/dev-ca.pem=$(BF2_CA)
endif

# Apps kept in their own repositories: BETTERFLY_DIR=<a Betterfly2-vOS-Client checkout> builds its
# app from its vos.mk, which adds to EXTRA_APP_DEPS and EXTRA_APP_FILES (mkvfs arguments: --file,
# and --override to change a default file such as /etc/vos/dock.conf)
EXTRA_APP_DEPS  :=
EXTRA_APP_FILES :=
BETTERFLY_DIR ?=
ifneq ($(BETTERFLY_DIR),)
include $(BETTERFLY_DIR)/vos.mk
endif

$(USER_WS_TEST_ELF): $(USER_DIR)/apps/ws_test.vl $(CHAT_PB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(dir $(CHAT_PB)) $(USER_DIR)/apps/ws_test.vl -o $@ -lssl -lcrypto

$(TEST_TLS_STAMP): toolchain/make_test_tls.sh
	./toolchain/make_test_tls.sh build/test-tls

$(USER_ANIM_TEST_ELF): $(USER_DIR)/apps/anim_test.vl $(USER_DIR)/display/anim.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display $(USER_DIR)/apps/anim_test.vl -o $@ -lm

$(USER_VEDIT_ELF): $(USER_DIR)/apps/vedit.vl $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display $(USER_DIR)/apps/vedit.vl -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_VMON_ELF): $(USER_DIR)/apps/vmon.vl $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display $(USER_DIR)/apps/vmon.vl -o $@ -lvosdisplay $(TEXT_LIBS) -lm

$(TZDATA_STAMP): toolchain/build_tzdata.py
	python3 toolchain/build_tzdata.py -o build/zoneinfo

$(WALLPAPERS_STAMP): toolchain/gen_wallpapers.py
	python3 toolchain/gen_wallpapers.py -o build/wallpapers

$(SOUNDS_STAMP): toolchain/gen_sounds.py
	python3 toolchain/gen_sounds.py -o build/sounds

$(USER_VSESSION_ELF): $(USER_DIR)/apps/vsession.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_SESSION_TEST_ELF): $(USER_DIR)/apps/session_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_DOAS_ELF): toolchain/build_doas.sh $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_doas.sh $@

$(USER_DROPBEAR_ELF): toolchain/build_dropbear.sh $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_dropbear.sh $@

PYLIBS_STAMP := $(BUILD_DIR)/pylibs.stamp
CA_CERTS_STAMP := build/ssl/certs/ca-certificates.crt
PYTHON_STAMP := $(BUILD_DIR)/python.stamp
# The vLang runtime's tls/http streams (vlang_tls.c) are built against this OpenSSL
$(VLANGRT_LIB): $(PYLIBS_STAMP)

$(PYLIBS_STAMP): toolchain/build_zlib.sh toolchain/build_bzip2.sh toolchain/build_xz.sh \
		toolchain/build_libffi.sh toolchain/build_expat.sh toolchain/build_sqlite.sh \
		toolchain/build_openssl.sh $(MUSL_LIBC) $(BUILTINS_LIB) $(USER_DEBUG_STAMP)
	./toolchain/build_zlib.sh
	./toolchain/build_bzip2.sh
	./toolchain/build_xz.sh
	./toolchain/build_libffi.sh
	./toolchain/build_expat.sh
	./toolchain/build_sqlite.sh
	./toolchain/build_openssl.sh
	touch $@

$(CA_CERTS_STAMP): toolchain/build_ca_certs.sh
	./toolchain/build_ca_certs.sh

$(PYTHON_STAMP): toolchain/build_python.sh toolchain/vos-cc-dyn $(PYLIBS_STAMP) $(SHARED_STAMP)
	./toolchain/build_python.sh
	touch $@

$(USER_MM_TEST_ELF): $(USER_DIR)/apps/mm_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -o $@

# Uses <linux/fb.h> and <linux/input.h>, which build_debug.sh installs with the other Linux headers.
# Those keep the kernel's guard against direct use, which __EXPORTED_HEADERS__ passes.
$(USER_FBTEST_ELF): $(USER_DIR)/apps/fbtest.c $(USER_DIR)/include/vos_fb.h $(USER_DEBUG_STAMP)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -D__EXPORTED_HEADERS__ \
		-idirafter $(BUILD_DIR)/linux-headers/include $< -o $@

# SDL2 with the vOS drivers (window server and framebuffer), as a static library in the sysroot,
# and its examples
$(SDL_STAMP): toolchain/build_sdl.sh toolchain/sdl/SDL_vosfbvideo.c toolchain/sdl/SDL_vosdisplayvideo.c \
		toolchain/sdl/SDL_vosdspaudio.c $(DISPLAY_LIB) $(DISPLAY_HEADER) $(DSP_HEADER) $(MUSL_LIBC) $(BUILTINS_LIB) $(USER_DEBUG_STAMP)
	LLVM_AR="$(LLVM_AR)" ./toolchain/build_sdl.sh
	touch $@

$(USER_SDL_DEMO_ELF): $(USER_DIR)/apps/sdl_demo.c $(SDL_STAMP)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(SYSROOT)/usr/include/SDL2 $< \
		-L$(SYSROOT)/usr/lib -lSDL2 -lm -o $@

# The window server's GPU compositor (Vitra on VirtIO-GPU 3D), in C under vdisplay
GPUCOMP_DIR := $(BUILD_DIR)/display/gpu
GPUCOMP_OBJ := $(GPUCOMP_DIR)/gpucomp.o

$(GPUCOMP_DIR)/gc_%_vsl.h: $(USER_DIR)/display/gpu/%.vsl $(HOST_VSLC)
	@mkdir -p $(dir $@)
	$(HOST_VSLC) $< -o $@ --prefix gc_$*_vsl

$(GPUCOMP_OBJ): $(USER_DIR)/display/gpu/gpucomp.c $(GPUCOMP_DIR)/gc_quad_vsl.h $(GPUCOMP_DIR)/gc_glass_vsl.h $(VITRA_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) -Wno-parentheses-equality -I$(GPUCOMP_DIR) -c $< -o $@

$(USER_VDISPLAY_ELF): $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC) $(GPUCOMP_OBJ) $(VITRA_LIB)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $(USER_DIR)/display/vdisplay.vl -o $@ $(GPUCOMP_OBJ) -lvitra -lvosdisplay $(TEXT_LIBS) $(IMG_LIBS) -lm

$(USER_WSDEMO_ELF): $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $(USER_DIR)/display/wsdemo.vl -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_IMDEMO_ELF): $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $(USER_DIR)/display/imdemo.vl -o $@ -lvosdisplay $(TEXT_LIBS)

$(FREETYPE_LIB): toolchain/build_freetype.sh $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_freetype.sh

$(FONTS_STAMP): toolchain/build_fonts.sh
	./toolchain/build_fonts.sh

# MiSans, HarmonyOS Sans and LXGW Neo XiHei; the last is written last
CJK_FONT_STAMP := build/fonts/lxgw-neo-xihei/LXGWNeoXiHei.ttf
$(CJK_FONT_STAMP): toolchain/build_cjk_font.sh
	./toolchain/build_cjk_font.sh

TEXTLIBS_STAMP := $(BUILD_DIR)/textlibs.stamp
TEXT_LIBS := -lharfbuzz -lfreetype -lm
$(TEXTLIBS_STAMP): toolchain/build_harfbuzz.sh toolchain/build_fontconfig.sh toolchain/build_icu.sh \
		$(FREETYPE_LIB) $(PYLIBS_STAMP) $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_harfbuzz.sh
	./toolchain/build_fontconfig.sh
	./toolchain/build_icu.sh
	touch $@

$(USER_VTERM_ELF): $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $(USER_DIR)/display/vterm.vl -o $@ -lvosdisplay $(TEXT_LIBS)

# The desktop: the menu bar and Dock, a clock, an image viewer, and the login screen
$(BUILD_DIR)/user_vshell.elf $(BUILD_DIR)/user_vlens.elf $(BUILD_DIR)/user_vgreeter.elf $(BUILD_DIR)/user_vopen.elf \
		$(BUILD_DIR)/user_vnotify.elf $(BUILD_DIR)/user_vtrash.elf: \
		$(BUILD_DIR)/user_%.elf: $(USER_DIR)/display/%.vl $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $< -o $@ -lvosdisplay $(TEXT_LIBS) $(IMG_LIBS)

# Visor, the UI framework (docs/visor.md): its tests and examples
$(USER_VCLOCK_ELF): $(USER_DIR)/display/vclock.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_VISOR_TEST_ELF): $(USER_DIR)/visor/tests/visor_test.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_KIT_TEST_ELF): $(USER_DIR)/visor/tests/kit_test.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_TODO_ELF): $(USER_DIR)/visor/examples/todo.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_SCENE_TEST_ELF): $(USER_DIR)/visor/tests/scene_test.vl $(VISOR_SRC) $(DISPLAY_SRC) $(USER_DIR)/vitra/vlang/vitra.vl \
		$(VITRA_LIB) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display -I $(USER_DIR)/vitra/vlang $< -o $@ -lvitra -lvosdisplay $(TEXT_LIBS)

$(USER_UI_TEST_ELF): $(USER_DIR)/visor/tests/ui_test.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_KITDEMO_ELF): $(USER_DIR)/visor/examples/kitdemo.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ -lvosdisplay $(TEXT_LIBS)

$(USER_VISOR_HELLO_ELF): $(USER_DIR)/visor/examples/hello.vl $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ -lvosdisplay $(TEXT_LIBS)

$(BUILD_DIR)/user_vview.elf: $(USER_DIR)/display/vview.vl $(VOS_CAP_FFI_OBJ) $(VISOR_SRC) $(DISPLAY_SRC) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/visor -I $(USER_DIR)/display $< -o $@ $(VOS_CAP_FFI_OBJ) -lvosdisplay $(TEXT_LIBS) $(IMG_LIBS)

# The C client library goes into the sysroot, so programs built for vOS (and in vOS) can use it
$(DISPLAY_HEADER): $(USER_DIR)/include/vos_display.h $(MUSL_LIBC)
	@mkdir -p $(dir $@)
	cp $< $@

IMGLIBS_STAMP := $(BUILD_DIR)/imglibs.stamp
IMG_LIBS := -lpng16 -ljpeg -lwebpdecoder -lz -lm
$(IMGLIBS_STAMP): toolchain/build_libpng.sh toolchain/build_libjpeg.sh toolchain/build_libwebp.sh $(PYLIBS_STAMP)
	./toolchain/build_libpng.sh
	./toolchain/build_libjpeg.sh
	./toolchain/build_libwebp.sh
	touch $@

DISPLAY_LIB_SRC := $(USER_DIR)/lib/vos_display.c $(USER_DIR)/lib/vd_text.c $(USER_DIR)/lib/vd_font_file.c \
                   $(USER_DIR)/lib/vd_pty.c $(USER_DIR)/lib/vd_image.c
DISPLAY_LIB_OBJ := $(patsubst $(USER_DIR)/lib/%.c,$(BUILD_DIR)/display-lib/%.o,$(DISPLAY_LIB_SRC))
$(DISPLAY_LIB): $(DISPLAY_LIB_SRC) $(USER_DIR)/lib/vd_font8x8.h $(USER_DIR)/lib/vd_text_impl.h $(DISPLAY_HEADER) \
		$(FREETYPE_LIB) $(IMGLIBS_STAMP) $(TEXTLIBS_STAMP) $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(BUILD_DIR)/display-lib
	$(foreach src,$(DISPLAY_LIB_SRC),$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(SYSROOT)/usr/include -I$(SYSROOT)/usr/include/freetype2 -I$(SYSROOT)/usr/include/harfbuzz -c $(src) -o $(patsubst $(USER_DIR)/lib/%.c,$(BUILD_DIR)/display-lib/%.o,$(src)) &&) true
	rm -f $@
	$(LLVM_AR) rcs $@ $(DISPLAY_LIB_OBJ)

# Vitra (docs/vitra-plan.md): libvitra.a and its headers go into the sysroot like libvosdisplay
VITRA_SRC := $(wildcard $(USER_DIR)/vitra/src/*.c)
VITRA_OBJ := $(patsubst $(USER_DIR)/vitra/src/%.c,$(BUILD_DIR)/vitra/%.o,$(VITRA_SRC))
# NEON doubles Vitra's speed on AArch64. On RISC-V, QEMU emulates RVV element by element, and
# auto-vectorized 4-lane loops ran 1.7x slower than scalar code (vitra_cube, 125 cubes), so not there.
VITRA_SIMD := $(if $(filter aarch64,$(ARCH)),-msimd,)
VITRA_CFLAGS := -std=gnu11 -O2 -fPIC $(VITRA_SIMD) -Wall -Wextra -Werror -D__EXPORTED_HEADERS__ -I$(USER_DIR)/vitra/include \
	-I$(USER_DIR)/vitra/src -I$(USER_DIR)/include -idirafter $(BUILD_DIR)/linux-headers/include

$(HOST_VSLC): $(USER_DIR)/vitra/vslc/vslc.c $(USER_DIR)/vitra/vslc/tgsi_emit.inc
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -lm -o $@

$(VITRA_PHONG_VSL_H): $(USER_DIR)/vitra/examples/phong.vsl $(HOST_VSLC)
	@mkdir -p $(dir $@)
	$(HOST_VSLC) $< -o $@ --prefix phong_vsl

$(VITRA_TUNNEL_VSL_H): $(USER_DIR)/vitra/examples/tunnel.vsl $(HOST_VSLC)
	@mkdir -p $(dir $@)
	$(HOST_VSLC) $< -o $@ --prefix tunnel_vsl

$(USER_VSLC_ELF): $(USER_DIR)/vitra/vslc/vslc.c $(USER_DIR)/vitra/vslc/tgsi_emit.inc $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -lm -o $@

$(VITRA_HEADERS): $(SYSROOT)/usr/include/%: $(USER_DIR)/vitra/include/% $(MUSL_LIBC)
	@mkdir -p $(dir $@)
	cp $< $@

$(BUILD_DIR)/vitra/%.o: $(USER_DIR)/vitra/src/%.c $(USER_DIR)/vitra/src/internal.h $(VITRA_HEADERS) $(DISPLAY_HEADER) \
		$(USER_DIR)/include/vos_fb.h $(MUSL_LIBC) $(BUILTINS_LIB) $(USER_DEBUG_STAMP)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) -c $< -o $@

$(VITRA_LIB): $(VITRA_OBJ)
	rm -f $@
	$(LLVM_AR) rcs $@ $(VITRA_OBJ)

$(USER_VITRA_TEST_ELF): $(USER_DIR)/vitra/tests/vitra_test.c $(VITRA_PHONG_VSL_H) $(VITRA_LIB) $(DISPLAY_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) -I$(BUILD_DIR)/vitra $< -L$(SYSROOT)/usr/lib -lvitra -lvosdisplay $(TEXT_LIBS) -o $@

$(USER_VITRA_GPU_TEST_ELF): $(USER_DIR)/vitra/tests/vitra_gpu_test.c $(VITRA_PHONG_VSL_H) $(VITRA_TUNNEL_VSL_H) $(VITRA_LIB) $(DISPLAY_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) -I$(BUILD_DIR)/vitra $< -L$(SYSROOT)/usr/lib -lvitra -lvosdisplay $(TEXT_LIBS) -o $@

$(USER_VITRA_VSL_TEST_ELF): $(USER_DIR)/vitra/tests/vitra_vsl_test.c $(VITRA_LIB) $(DISPLAY_LIB) $(FREETYPE_LIB) $(SHARED_STAMP)
	@mkdir -p $(dir $@)
	$(DYN_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -fPIE -pie -Wl,--dynamic-linker=$(LDSO) \
		-I$(USER_DIR)/vitra/include -I$(USER_DIR)/include \
		$(SYSROOT)/usr/lib/Scrt1.o $(SYSROOT)/usr/lib/crti.o $< \
		$(VITRA_LIB) $(DISPLAY_LIB) $(SYSROOT)/usr/lib/libharfbuzz.a $(FREETYPE_LIB) -L$(SHARED_LIBS) -lc \
		$(SYSROOT)/usr/lib/libclang_rt.builtins.a $(SYSROOT)/usr/lib/crtn.o -o $@

$(USER_VITRA_CUBE_ELF): $(USER_DIR)/vitra/examples/cube.c $(VITRA_LIB) $(DISPLAY_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) $< -L$(SYSROOT)/usr/lib -lvitra -lvosdisplay $(TEXT_LIBS) -o $@

$(USER_VITRA_OBJ_ELF): $(USER_DIR)/vitra/examples/obj.c $(VITRA_LIB) $(DISPLAY_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) $< -L$(SYSROOT)/usr/lib -lvitra -lvosdisplay $(TEXT_LIBS) -o $@

$(USER_VITRA_SHOWCASE_ELF): $(USER_DIR)/vitra/examples/showcase.c $(VITRA_PHONG_VSL_H) $(VITRA_LIB) $(DISPLAY_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) -I$(BUILD_DIR)/vitra $< -L$(SYSROOT)/usr/lib -lvitra -lvosdisplay $(TEXT_LIBS) -o $@

$(USER_VITRA_TUNNEL_ELF): $(USER_DIR)/vitra/examples/tunnel.c $(VITRA_TUNNEL_VSL_H) $(VITRA_LIB) $(DISPLAY_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) $(VITRA_CFLAGS) -I$(BUILD_DIR)/vitra $< -L$(SYSROOT)/usr/lib -lvitra -lvosdisplay $(TEXT_LIBS) -o $@

$(VITRA_KNOT_OBJ): $(USER_DIR)/vitra/examples/make_knot.py
	@mkdir -p $(dir $@)
	python3 $< $@

$(VITRA_KNOT_GLB): $(USER_DIR)/vitra/examples/make_knot_glb.py
	@mkdir -p $(dir $@)
	python3 $< $@

$(USER_VITRA_CUBE_VL_ELF): $(USER_DIR)/vitra/examples/cube.vl $(USER_DIR)/vitra/vlang/vitra.vl $(DISPLAY_SRC) \
		$(VITRA_LIB) $(DISPLAY_LIB) $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) -I $(USER_DIR)/display -I $(USER_DIR)/vitra/vlang $< -o $@ -lvitra -lvosdisplay $(TEXT_LIBS)

$(USER_WSHELLO_ELF): $(USER_DIR)/apps/wshello.c $(DISPLAY_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror $< -L$(SYSROOT)/usr/lib -lvosdisplay -o $@

$(USER_FS_TEST_ELF): $(USER_DIR)/apps/fs_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_CLONE_TEST_ELF): $(USER_DIR)/apps/clone_test.c $(USER_DIR)/include/vos_cap.h $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I$(USER_DIR)/include $< -o $@

$(USER_TIMER_TEST_ELF): $(USER_DIR)/apps/timer_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_UNIX_TEST_ELF): $(USER_DIR)/apps/unix_test.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_BASH_ELF): toolchain/build_bash.sh $(MUSL_LIBC) $(BUILTINS_LIB)
	./toolchain/build_bash.sh $@

# GNU make, tmux, and htop
$(USER_TOOLS_STAMP): toolchain/build_tools.sh $(USER_BASH_ELF)
	./toolchain/build_tools.sh

# strace, gdb, and gdbserver
$(USER_DEBUG_STAMP): toolchain/build_debug.sh toolchain/install_linux_headers.py $(USER_BASH_ELF)
	./toolchain/build_debug.sh

# Vim takes the vLang syntax plugin from the vLang repository.
$(USER_VIM_ELF): toolchain/build_vim.sh user/vim/vimrc $(wildcard $(VLANG_DIR)/editors/vim/*/*.vim) $(USER_BASH_ELF)
	./toolchain/build_vim.sh

# fish 4, in Rust; also stages /etc/fish in build/fish-root.
$(USER_FISH_ELF): toolchain/build_fish.sh $(RUST_TARGET_DEPS)
	./toolchain/build_fish.sh

# rustc and cargo for vOS itself
$(RUSTC_STAMP): toolchain/build_rustc.sh toolchain/rust/vos-host-cc $(wildcard toolchain/rust/rustc-patches/*.patch) \
		$(LIBCXX_LIB) $(SHARED_STAMP) $(PYLIBS_STAMP)
	./toolchain/build_rustc.sh

# std compiled for the vOS Rust target, and a program that checks it
$(USER_RUST_TEST_ELF): $(USER_DIR)/apps/rust_test/Cargo.toml $(USER_DIR)/apps/rust_test/Cargo.lock \
		$(wildcard $(USER_DIR)/apps/rust_test/src/*.rs) $(RUST_TARGET_DEPS)
	CARGO_TARGET_DIR=$(abspath $(BUILD_DIR)/rust) ./toolchain/vos-cargo build --release --locked \
		--manifest-path $(USER_DIR)/apps/rust_test/Cargo.toml
	cp $(BUILD_DIR)/rust/$$(./toolchain/vos-cargo print-target)/release/rust_test $@

$(USER_VSH_ELF): $(USER_DIR)/apps/vsh.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(USER_VLANG_TOOL_ELF): $(USER_DIR)/apps/vlang_tool.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $< -o $@

# vLang's own test of its os module
$(BUILD_DIR)/user_os_test.elf: $(VLANG_DIR)/test/test_os.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $< -o $@

$(BUILD_DIR)/user_%.elf: $(USER_DIR)/apps/%.vl $(USER_DIR)/apps/cli.vl $(VLANGRT_LIB) $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANG_VOS) $< -o $@

$(USER_VLANGC_ELF): $(LLVM_CORE_LIB) $(VLANG_COMPILER_SRC)
	./toolchain/build_vlangc_target.sh $@

# fcitx5 with the vOS frontend (docs/input-methods.md)
FCITX5_ROOT := $(BUILD_DIR)/fcitx5-root
FCITX5_STAMP := $(FCITX5_ROOT)/usr/bin/fcitx5
# librime and its dependencies in the sysroot, and Rime's data (build/rime-data, the same for
# both architectures)
RIME_LIB := $(SYSROOT)/usr/lib/librime.a
RIME_DATA := build/rime-data
$(RIME_LIB): toolchain/build_rime.sh $(LIBCXX_LIB)
	./toolchain/build_rime.sh

$(FCITX5_STAMP): toolchain/build_fcitx5.sh $(wildcard $(USER_DIR)/fcitx5/vos/*) $(DISPLAY_LIB) $(DISPLAY_HEADER) $(LIBCXX_LIB) $(TEXTLIBS_STAMP) $(RIME_LIB)
	USER_DIR=$(abspath $(USER_DIR)) ./toolchain/build_fcitx5.sh

# The image is judged by a stamp written when it is built, not by its own time: QEMU writes to
# the image while it runs, and a VM left running would make it look newer than what changed
DISK_STAMP := $(DISK_IMG).built

$(DISK_IMG): $(DISK_STAMP)
	@if [ ! -f $@ ]; then rm -f $(DISK_STAMP); $(MAKE) --no-print-directory $@; fi

$(DISK_STAMP): $(USER_ELFS) $(USER_BF2_CLIENT_ELF) $(EXTRA_APP_DEPS) $(RUST_NATIVE_DEPS) $(USER_ETC) $(APP_BUNDLE_DEPS) toolchain/mkvfs.py $(MIMALLOC_A) $(MIMALLOC_SO) $(ICON_FILES) $(LOCALE_FILES) $(KEYMAPS_SRC) $(PYTHON_STAMP) $(CA_CERTS_STAMP) $(CJK_FONT_STAMP) $(TEST_TLS_STAMP) $(FCITX5_STAMP)
	python3 toolchain/mkvfs.py -o $(DISK_IMG) --size-mb $(DISK_SIZE_MB) --inodes 16384 \
		--file /usr/bin/fcitx5=$(FCITX5_STAMP) \
		--tree /usr/share/fcitx5=$(FCITX5_ROOT)/usr/share/fcitx5 \
		--tree /usr/share/locale=$(FCITX5_ROOT)/usr/share/locale \
		--tree /usr/share/libhangul=$(FCITX5_ROOT)/usr/share/libhangul \
		--tree /usr/share/rime-data=$(RIME_DATA) \
		--file /sbin/init=$(USER_INIT_ELF) \
		--file /sbin/launchd=$(USER_LAUNCHD_ELF) \
		--symlink /usr/bin/launchctl=/sbin/launchd \
		--file /usr/bin/gencat=$(USER_GENCAT_ELF) \
		$(foreach c,$(POSIX_C_TOOLS),--file /usr/bin/$(c)=$(BUILD_DIR)/posix/$(c).elf) \
		--symlink /usr/bin/ngettext=gettext \
		--symlink /usr/bin/uncompress=compress \
		--symlink /usr/bin/batch=at \
		--symlink /usr/sbin/atd=/usr/bin/at \
		--file /usr/bin/c17=$(USER_DIR)/apps/posix/c17 \
		--file /usr/bin/file=$(USER_DIR)/apps/posix/file \
		--tree /usr=$(BUILD_DIR)/posix-tools \
		--symlink /usr/bin/lex=flex \
		$(foreach c,admin cdc delta get prs prt rmdel sact unget val,--symlink /usr/libexec/cssc/$(c)=/usr/bin/$(c)) \
		--symlink /usr/bin/ex=/bin/vim \
		--file /bin/bash=$(USER_BASH_ELF) \
		--symlink /bin/sh=bash \
		--file /bin/fish=$(USER_FISH_ELF) \
		--symlink /bin/fish_indent=fish \
		--symlink /bin/fish_key_reader=fish \
		--tree /etc/fish=$(BUILD_DIR)/fish-root/etc/fish \
		--file /bin/vim=$(USER_VIM_ELF) \
		--symlink /bin/vi=vim \
		--symlink /bin/view=vim \
		--symlink /bin/vimdiff=vim \
		--file /bin/xxd=$(dir $(USER_VIM_ELF))xxd \
		--tree /usr/share/vim=$(BUILD_DIR)/vim-root \
		--file /usr/bin/make=$(BUILD_DIR)/tools-bin/make \
		--file /usr/bin/tmux=$(BUILD_DIR)/tools-bin/tmux \
		--file /usr/bin/htop=$(BUILD_DIR)/tools-bin/htop \
		--file /usr/bin/strace=$(BUILD_DIR)/debug-bin/strace \
		--file /usr/bin/gdb=$(BUILD_DIR)/debug-bin/gdb \
		--file /usr/bin/gdbserver=$(BUILD_DIR)/debug-bin/gdbserver \
		--tree /usr=$(BUILD_DIR)/clang-root \
		$(RUST_NATIVE_FILES) \
		--symlink /usr/bin/clang++=clang \
		--symlink /usr/bin/cc=clang \
		--symlink /usr/bin/c++=clang \
		--symlink /usr/bin/ranlib=ar \
		--symlink /usr/bin/objcopy=strip \
		--tree /usr/include=$(SYSROOT)/usr/include \
		--file /usr/include/c++/v1/vos_std.hpp=$(BUILD_DIR)/clang-pch/vos_std.hpp \
		--file /usr/include/c++/v1/vos_std.hpp.pch=$(BUILD_DIR)/clang-pch/vos_std.hpp.pch \
		--file /usr/include/c++/v1/vos_std.O2.hpp.pch=$(BUILD_DIR)/clang-pch/vos_std.O2.hpp.pch \
		--file /bin/vsh=$(USER_VSH_ELF) \
		$(foreach c,$(VLANG_COMMANDS),--file /bin/$(c)=$(BUILD_DIR)/user_$(c).elf) \
		--file /bin/busybox=$(USER_BUSYBOX_ELF) \
		--links /bin/busybox=$(USER_BUSYBOX_ELF:.elf=.links) \
		--file /bin/vlangc=$(USER_VLANGC_ELF) \
		--file /bin/llc=$(USER_LLC_ELF) \
		--file /bin/ld.lld=$(USER_LLD_ELF) \
		--file /usr/vos/bin/hello=$(USER_HELLO_ELF) \
		--file /usr/vos/bin/musl_test=$(USER_MUSL_TEST_ELF) \
		--file /usr/vos/bin/cpp_test=$(USER_CPP_TEST_ELF) \
		--file /usr/vos/bin/smp_test=$(USER_SMP_TEST_ELF) \
		--file /usr/vos/bin/net_test=$(USER_NET_TEST_ELF) \
		--file /usr/vos/bin/os_test=$(BUILD_DIR)/user_os_test.elf \
		--file /usr/vos/bin/posix_test=$(USER_POSIX_TEST_ELF) \
		--file /usr/vos/bin/kernel_test=$(USER_KERNEL_TEST_ELF) \
		--file /usr/vos/bin/dyn_test=$(USER_DYN_TEST_ELF) \
		--file $(LDSO)=$(SHARED_LIBS)/libc.so \
		--file /usr/lib/libmimalloc.a=$(MIMALLOC_A) \
		--file /usr/lib/libmimalloc.so=$(MIMALLOC_SO) \
		--mode $(LDSO)=0755 \
		--symlink /usr/lib/libc.so=$(LDSO) \
		--symlink /usr/bin/ldd=$(LDSO) \
		--file /usr/lib/libc++.so.1=$(SHARED_LIBS)/libc++.so.1 \
		--symlink /usr/lib/libc++.so=libc++.so.1 \
		--file /usr/lib/libdyntest.so=$(USER_DYN_LIB) \
		--file /usr/lib/Scrt1.o=$(SYSROOT)/usr/lib/Scrt1.o \
		--file /usr/vos/bin/fs_test=$(USER_FS_TEST_ELF) \
		--file /usr/vos/bin/clone_test=$(USER_CLONE_TEST_ELF) \
		--file /usr/vos/bin/pty_test=$(USER_PTY_TEST_ELF) \
		--file /usr/vos/bin/timer_test=$(USER_TIMER_TEST_ELF) \
		--file /usr/vos/bin/mm_test=$(USER_MM_TEST_ELF) \
		--file /usr/vos/bin/fbtest=$(USER_FBTEST_ELF) \
		--file /usr/vos/bin/sdl_demo=$(USER_SDL_DEMO_ELF) \
		--file /usr/bin/vdisplay=$(USER_VDISPLAY_ELF) \
		--file /usr/bin/vshell=$(USER_VSHELL_ELF) \
		--file /usr/bin/vopen=$(USER_VOPEN_ELF) \
		--file /usr/bin/vtrash=$(USER_VTRASH_ELF) \
		--file /usr/bin/vnotify=$(USER_VNOTIFY_ELF) \
		--file /usr/vos/bin/visor_test=$(USER_VISOR_TEST_ELF) \
		--file /usr/vos/bin/kit_test=$(USER_KIT_TEST_ELF) \
		--file /usr/vos/bin/ui_test=$(USER_UI_TEST_ELF) \
		--file /usr/vos/bin/scene_test=$(USER_SCENE_TEST_ELF) \
		--file /usr/bin/visor_hello=$(USER_VISOR_HELLO_ELF) \
		--file /usr/bin/visor_kitdemo=$(USER_KITDEMO_ELF) \
		--file /usr/bin/visor_todo=$(USER_TODO_ELF) \
		--file /usr/bin/vgreeter=$(USER_VGREETER_ELF) \
		--file /usr/bin/desktop=$(USER_DIR)/display/desktop \
		--mode /usr/bin/desktop=0755 \
		--tree /usr/share/vos/keymaps=$(USER_DIR)/display/keymaps \
		--tree /usr/share/vos/icons=$(USER_DIR)/share/icons \
		--tree /usr/share/vos/locale=$(USER_DIR)/share/locale \
		--tree /usr/share/vos/pictures=$(USER_DIR)/share/pictures \
		--file /usr/vos/bin/wsdemo=$(USER_WSDEMO_ELF) \
		--file /usr/vos/bin/imdemo=$(USER_IMDEMO_ELF) \
		--file /usr/vos/bin/wshello=$(USER_WSHELLO_ELF) \
		--file /usr/lib/libvosdisplay.a=$(DISPLAY_LIB) \
		--file /usr/lib/libvitra.a=$(VITRA_LIB) \
		--file /usr/vos/bin/vitra_test=$(USER_VITRA_TEST_ELF) \
		--file /usr/bin/vitra_cube=$(USER_VITRA_CUBE_ELF) \
		--file /usr/bin/vitra_cube_vl=$(USER_VITRA_CUBE_VL_ELF) \
		--file /usr/bin/vitra_obj=$(USER_VITRA_OBJ_ELF) \
		--file /usr/bin/vitra_showcase=$(USER_VITRA_SHOWCASE_ELF) \
		--file /usr/bin/vitra_tunnel=$(USER_VITRA_TUNNEL_ELF) \
		--file /usr/bin/vslc=$(USER_VSLC_ELF) \
		--file /usr/vos/bin/vitra_vsl_test=$(USER_VITRA_VSL_TEST_ELF) \
		--file /usr/vos/bin/vitra_gpu_test=$(USER_VITRA_GPU_TEST_ELF) \
		--file /usr/share/vitra/models/knot.obj=$(VITRA_KNOT_OBJ) \
		--file /usr/share/vitra/models/knot.glb=$(VITRA_KNOT_GLB) \
		--file /usr/share/vitra/shaders/phong.vsl=$(USER_DIR)/vitra/examples/phong.vsl \
		--file /usr/share/vitra/shaders/tunnel.vsl=$(USER_DIR)/vitra/examples/tunnel.vsl \
		--file /usr/share/vlang/vitra.vl=$(USER_DIR)/vitra/vlang/vitra.vl \
		--file /usr/lib/libfreetype.a=$(FREETYPE_LIB) \
		--file /usr/lib/libharfbuzz.a=$(SYSROOT)/usr/lib/libharfbuzz.a \
		--tree /usr/share/fonts/dejavu=build/fonts/dejavu \
		--tree /usr/share/fonts/source-sans=build/fonts/source-sans \
		--tree /usr/share/fonts/noto-mono=build/fonts/noto-mono \
		--tree /usr/share/fonts/inconsolata=build/fonts/inconsolata \
		--tree /usr/share/fonts/misans=build/fonts/misans \
		--tree /usr/share/fonts/harmonyos-sans=build/fonts/harmonyos-sans \
		--tree /usr/share/fonts/lxgw-neo-xihei=build/fonts/lxgw-neo-xihei \
		--file /usr/lib/sdl2-examples/testsprite2=$(SDL_EXAMPLES)/testsprite2 \
		--file /usr/lib/sdl2-examples/testdraw2=$(SDL_EXAMPLES)/testdraw2 \
		--file /usr/lib/sdl2-examples/icon.bmp=$(SDL_EXAMPLES)/icon.bmp \
		--mode /usr/lib/sdl2-examples/testsprite2=0755 \
		--mode /usr/lib/sdl2-examples/testdraw2=0755 \
		--symlink /usr/bin/testsprite2=/usr/lib/sdl2-examples/testsprite2 \
		--symlink /usr/bin/testdraw2=/usr/lib/sdl2-examples/testdraw2 \
		--file /usr/lib/libSDL2.a=$(SYSROOT)/usr/lib/libSDL2.a \
		--file /usr/lib/libSDL2main.a=$(SYSROOT)/usr/lib/libSDL2main.a \
		--file /usr/vos/bin/unix_test=$(USER_UNIX_TEST_ELF) \
		--file /usr/vos/bin/rust_test=$(USER_RUST_TEST_ELF) \
		$(CONFORM_VFS_ARGS) \
		--file /usr/vos/bin/dns_test=$(USER_DNS_TEST_ELF) \
		--file /usr/vos/bin/vprof=$(USER_VPROF_ELF) \
		--file /usr/vos/bin/kcov_test=$(USER_KCOV_TEST_ELF) \
		--file /usr/vos/bin/asid_test=$(USER_ASID_TEST_ELF) \
		--file /usr/vos/bin/huge_test=$(USER_HUGE_TEST_ELF) \
		--file /usr/vos/bin/oom_test=$(USER_OOM_TEST_ELF) \
		--file /usr/vos/bin/swap_test=$(USER_SWAP_TEST_ELF) \
		--file /usr/vos/bin/cap_test=$(USER_CAP_TEST_ELF) \
		--file /usr/vos/bin/port_test=$(USER_PORT_TEST_ELF) \
		--file /usr/sbin/vrngd=$(USER_VRNGD_ELF) \
		--file /usr/vos/bin/drv_test=$(USER_DRV_TEST_ELF) \
		--file /usr/vos/bin/launchd_test=$(USER_LAUNCHD_TEST_ELF) \
		--file /usr/vos/bin/wq_test=$(USER_WQ_TEST_ELF) \
		--file /usr/vos/bin/pool_test=$(USER_POOL_TEST_ELF) \
		--file /usr/vos/bin/gpu3d_test=$(USER_GPU3D_TEST_ELF) \
		--file /usr/vos/bin/blk_test=$(USER_BLK_TEST_ELF) \
		--file /usr/vos/bin/journal_test=$(USER_JOURNAL_TEST_ELF) \
		--file /usr/bin/vtrace=$(USER_VTRACE_ELF) \
		--file /usr/vos/bin/sched_test=$(USER_SCHED_TEST_ELF) \
		--file /usr/vos/bin/qos_test=$(USER_QOS_TEST_ELF) \
		--file /usr/vos/bin/uring_test=$(USER_URING_TEST_ELF) \
		--file /usr/vos/bin/regress_test=$(USER_REGRESS_TEST_ELF) \
		--file /usr/bin/vplay=$(USER_VPLAY_ELF) \
		--file /usr/vos/bin/sound_test=$(USER_SOUND_TEST_ELF) \
		--file /usr/sbin/vsoundd=$(USER_VSOUNDD_ELF) \
		--file /usr/bin/vsound=$(USER_VSOUND_ELF) \
		--file /usr/vos/bin/vsound_test=$(USER_VSOUND_TEST_ELF) \
		--file /usr/vos/bin/sdl_audio_test=$(USER_SDL_AUDIO_TEST_ELF) \
		--file /usr/vos/bin/simd_test=$(USER_SIMD_TEST_ELF) \
		--file /usr/bin/vsettings=$(USER_VSETTINGS_ELF) \
		--file /usr/sbin/vsysctl=$(USER_VSYSCTL_ELF) \
		--symlink /usr/bin/vsysctl=/usr/sbin/vsysctl \
		--file /usr/sbin/vsntpd=$(USER_VSNTPD_ELF) \
		--file /usr/vos/bin/sysctl_test=$(USER_SYSCTL_TEST_ELF) \
		--file /usr/vos/bin/settings_test=$(USER_SETTINGS_TEST_ELF) \
		--file /usr/vos/bin/keymap_test=$(USER_KEYMAP_TEST_ELF) \
		--file /usr/vos/bin/prefs_backend_test=$(USER_PREFS_BACKEND_TEST_ELF) \
		--file /usr/vos/bin/prefs_smoke_test=$(USER_PREFS_SMOKE_TEST_ELF) \
		--file /usr/vos/bin/anim_test=$(USER_ANIM_TEST_ELF) \
		--file /usr/vos/bin/text_test=$(USER_TEXT_TEST_ELF) \
		--file /usr/vos/bin/i18n_test=$(USER_I18N_TEST_ELF) \
		--file /usr/vos/bin/https_test=$(USER_HTTPS_TEST_ELF) \
		--file /usr/vos/bin/ws_test=$(USER_WS_TEST_ELF) \
		$(BF2_DISK_FILES) \
		$(EXTRA_APP_FILES) \
		--tree /usr/share/vos/test-tls=build/test-tls \
		--file /usr/share/vos/test-tls/serve.py=$(USER_DIR)/share/test-tls/serve.py \
		--file /usr/vos/bin/vector_test=$(USER_VECTOR_TEST_ELF) \
		--file /usr/vos/bin/vlang_simd_test=$(USER_VLANG_SIMD_TEST_ELF) \
		--file /usr/include/vos_anim.h=$(USER_DIR)/include/vos_anim.h \
		$(APP_BUNDLE_ARGS) \
		--tree /usr/share/zoneinfo=build/zoneinfo \
		--symlink /etc/localtime=/usr/share/zoneinfo/UTC \
		--tree /usr/share/vos/wallpapers=build/wallpapers \
		--tree /usr/share/vos/sounds=build/sounds \
		--file /usr/sbin/vsession=$(USER_VSESSION_ELF) \
		--symlink /usr/bin/vsession=/usr/sbin/vsession \
		--file /usr/vos/bin/session_test=$(USER_SESSION_TEST_ELF) \
		--file /usr/bin/doas=$(USER_DOAS_ELF) \
		--mode /usr/bin/doas=4755 \
		--file /usr/bin/dropbearmulti=$(USER_DROPBEAR_ELF) \
		--symlink /usr/bin/dropbear=/usr/bin/dropbearmulti \
		--symlink /usr/sbin/dropbear=/usr/bin/dropbearmulti \
		--symlink /usr/bin/dbclient=/usr/bin/dropbearmulti \
		--symlink /usr/bin/ssh=/usr/bin/dropbearmulti \
		--symlink /usr/bin/dropbearkey=/usr/bin/dropbearmulti \
		--symlink /usr/bin/scp=/usr/bin/dropbearmulti \
		--tree /usr/share/terminfo=build/terminfo \
		--file /usr/vos/bin/boot_test=$(USER_BOOT_TEST_ELF) \
		--file /usr/vos/bin/vlang_hello=$(USER_VLANG_HELLO_ELF) \
		--file /usr/vos/bin/vlang_tool=$(USER_VLANG_TOOL_ELF) \
		--file /usr/vos/bin/touch=$(USER_TOUCH_ELF) \
		--file /usr/vos/bin/cp=$(USER_CP_ELF) \
		--file /usr/vos/bin/nl=$(USER_NL_ELF) \
		--file /usr/vos/bin/sort=$(USER_SORT_ELF) \
		--file /usr/vos/bin/find=$(USER_FIND_ELF) \
		--file /usr/vos/bin/hexdump=$(USER_HEXDUMP_ELF) \
		--file /usr/vos/bin/calc=$(USER_CALC_ELF) \
		--file /usr/lib/crt1.o=$(SYSROOT)/usr/lib/crt1.o \
		--file /usr/lib/crti.o=$(SYSROOT)/usr/lib/crti.o \
		--file /usr/lib/crtn.o=$(SYSROOT)/usr/lib/crtn.o \
		--file /usr/lib/libc.a=$(SYSROOT)/usr/lib/libc.a \
		--file /usr/lib/libclang_rt.builtins.a=$(SYSROOT)/usr/lib/libclang_rt.builtins.a \
		--file /usr/lib/libvlangrt.a=$(SYSROOT)/usr/lib/libvlangrt.a \
		--tree /usr=$(BUILD_DIR)/python-root/usr \
		--file /etc/ssl/certs/ca-certificates.crt=$(CA_CERTS_STAMP) \
		--symlink /etc/ssl/cert.pem=/etc/ssl/certs/ca-certificates.crt \
		--tree /etc=$(USER_DIR)/etc \
		--mode /etc/shadow=0600 \
		--mode /etc/gshadow=0600 \
		--mode /etc/doas.conf=0600 \
		--mode /bin/busybox=4755 \
		--mode /usr/bin/at=4755 \
		--mode /usr/bin/newgrp=4755 \
		--mode /usr/bin/write=2755 \
		--owner /usr/bin/write=0:5 \
		--symlink /etc/mtab=/proc/mounts \
		--tree /root=$(USER_DIR)/root \
		--file /home/calc.vl=$(USER_DIR)/apps/calc.vl \
		--file /home/async_basic.vl=$(VLANG_DIR)/test/async_basic.vl
	@touch $@

# A bring-up image for a new architecture (`make bringup`): only the C test programs, which
# test_init runs before it powers off. It needs musl and nothing else of the userland.
BRINGUP_IMG := $(BUILD_DIR)/disk-bringup.img
ARCH_TESTS := musl_test posix_test smp_test kernel_test mm_test fs_test timer_test unix_test pty_test
ARCH_TEST_ELFS := $(ARCH_TESTS:%=$(BUILD_DIR)/user_%.elf)

$(BUILD_DIR)/user_test_init.elf: $(USER_DIR)/apps/test_init.c $(MUSL_LIBC) $(BUILTINS_LIB)
	@mkdir -p $(dir $@)
	$(VOS_CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

bringup: $(BRINGUP_IMG)

$(BRINGUP_IMG): $(BUILD_DIR)/user_test_init.elf $(ARCH_TEST_ELFS) $(USER_ETC) toolchain/mkvfs.py
	python3 toolchain/mkvfs.py -o $@ --size-mb 128 \
		--file /sbin/init=$(BUILD_DIR)/user_test_init.elf \
		$(foreach t,$(ARCH_TESTS),--file /usr/vos/bin/$(t)=$(BUILD_DIR)/user_$(t).elf) \
		--tree /etc=$(USER_DIR)/etc \
		--mode /etc/shadow=0600 \
		--mode /etc/gshadow=0600 \
		--mode /etc/doas.conf=0600 \
		--symlink /etc/mtab=/proc/mounts \
		--tree /root=$(USER_DIR)/root

$(BUILD_DIR)/kernel/%.o: $(KERNEL_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD_DIR)/kernel-san/%.o: $(KERNEL_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) $(KERNEL_SAN_DEFS) $(if $(filter $<,$(KERNEL_SAN_NOINSTR)),$(KERNEL_SAN_NOINSTR_FLAGS),$(KERNEL_SAN_INSTR_FLAGS)) -c $< -o $@

$(BUILD_DIR)/kernel-kasan/%.o: $(KERNEL_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) $(KERNEL_KASAN_DEFS) $(if $(filter $<,$(KERNEL_KASAN_NOINSTR)),$(KERNEL_KASAN_NOINSTR_FLAGS),$(KERNEL_KASAN_INSTR_FLAGS)) -c $< -o $@

$(BUILD_DIR)/kernel/vl/%.ll: $(KERNEL_DIR)/vl/%.vl $(VLANGC)
	@mkdir -p $(dir $@)
	$(VLANGC) --freestanding --target $(KERNEL_VL_TRIPLE) -Werror -emit-ir $< -o $@

$(BUILD_DIR)/kernel/vl/%.o: $(BUILD_DIR)/kernel/vl/%.ll
	$(CC) $(TARGET_FLAGS) -O2 -Werror -c $< -o $@

$(BUILD_DIR)/kernel/vlrt/vlang_%.o: $(VLANG_DIR)/runtime/vlang_%.c $(VLANG_RUNTIME_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(COMMON_FLAGS) -DVLANG_FREESTANDING_NO_TLS -I$(VLANG_DIR)/runtime -c $< -o $@

$(KERNEL_ELF): $(KERNEL_OBJS) $(KERNEL_VLANG_OBJS) $(LINKER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) $(LDFLAGS) -o $@ $(KERNEL_OBJS) $(KERNEL_VLANG_OBJS)

$(KERNEL_IMG): $(KERNEL_ELF)
	$(OBJCOPY) -O binary $< $@

$(KERNEL_SAN_ELF): $(KERNEL_SAN_OBJS) $(KERNEL_VLANG_OBJS) $(LINKER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) -T $(LINKER_LD) -Map=$(KERNEL_SAN_MAP) -o $@ $(KERNEL_SAN_OBJS) $(KERNEL_VLANG_OBJS)

$(KERNEL_SAN_IMG): $(KERNEL_SAN_ELF)
	$(OBJCOPY) -O binary $< $@

$(KERNEL_KASAN_ELF): $(KERNEL_KASAN_OBJS) $(KERNEL_VLANG_OBJS) $(LINKER_LD)
	@mkdir -p $(dir $@)
	$(LD_LLD) -T $(LINKER_LD) -Map=$(KERNEL_KASAN_MAP) -o $@ $(KERNEL_KASAN_OBJS) $(KERNEL_VLANG_OBJS)

$(KERNEL_KASAN_IMG): $(KERNEL_KASAN_ELF)
	$(OBJCOPY) -O binary $< $@

-include $(KERNEL_OBJS:.o=.d)
-include $(KERNEL_SAN_OBJS:.o=.d)
-include $(KERNEL_KASAN_OBJS:.o=.d)

run: $(QEMU_KERNEL) $(DISK_IMG)
	$(QEMU) -serial mon:stdio $(QEMU_FLAGS)

# The same machine with a display window, a keyboard, and a tablet (/dev/fb0, /dev/input/*).
# The serial console stays in the terminal.
# The screen starts at 1440x900 points: on a Mac at twice the pixels (2880x1800), which vdisplay
# draws at scale 2 so that it is sharp on a Retina display. GUI_SIZE=WxH picks another size.
GUI_SIZE ?= $(shell [ "$$(uname -s)" = "Darwin" ] && echo 2880x1800 || echo 1440x900)
GPU_3D ?= 0
GUI_GPU_DEV := $(if $(filter 1,$(GPU_3D)),virtio-gpu-gl-device,virtio-gpu-device)
GUI_DEVICES := -device $(GUI_GPU_DEV),xres=$(word 1,$(subst x, ,$(GUI_SIZE))),yres=$(word 2,$(subst x, ,$(GUI_SIZE))) \
	-device virtio-keyboard-device -device virtio-tablet-device
AUDIO_BACKEND ?= $(shell [ "$$(uname -s)" = "Darwin" ] && echo coreaudio || echo none)
AUDIO_DEVICES := -audiodev $(AUDIO_BACKEND),id=snd0 -device virtio-sound-device,audiodev=snd0
# On macOS the picture scales with the QEMU window (drag it larger, or go full screen).
# On Linux with GPU_3D=1, use SDL with OpenGL enabled for Virgl.
# GUI_DISPLAY= turns this off.
GUI_DISPLAY ?= $(shell if [ "$$(uname -s)" = "Darwin" ]; then echo "-display cocoa,zoom-to-fit=on,zoom-interpolation=on"; elif [ "$(GPU_3D)" = "1" ]; then echo "-display sdl,gl=on"; fi)
run-gui: $(QEMU_KERNEL) $(DISK_IMG)
	$(QEMU) -serial mon:stdio $(filter-out -nographic,$(QEMU_FLAGS)) $(GUI_DEVICES) $(AUDIO_DEVICES) $(GUI_DISPLAY)

test: $(QEMU_KERNEL) $(DISK_IMG)
	python3 tests/smoke.py $(QEMU_KERNEL) $(DISK_IMG)

clean:
	rm -rf $(BUILD_DIR)/kernel $(BUILD_DIR)/user $(KERNEL_ELF) $(KERNEL_MAP) $(DISK_IMG) $(DISK_STAMP) $(USER_ELFS)

distclean:
	rm -rf $(BUILD_DIR) $(SYSROOT)
