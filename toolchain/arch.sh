# FILE: toolchain/arch.sh
# Sourced by the userland build scripts: what differs between target architectures.
# VOS_ARCH is riscv64 (the default) or aarch64. Expects ROOT_DIR to be set.
#
#   VOS_TRIPLE        the target triple (riscv64-unknown-linux-musl, ...)
#   VOS_ARCH_FLAGS    clang flags that select the ISA and ABI, after --target
#   VOS_TARGET_FLAGS  --target plus VOS_ARCH_FLAGS
#   VOS_TAG           suffix of the build directories in build/third_party (rv64, aarch64)
#   VOS_OUT           where finished programs go (build/ for RISC-V, build/<arch>/ otherwise)
#   VOS_SYSROOT       the musl/libc++ sysroot (the Makefile exports it)
#   VOS_LINUX_ARCH    the architecture's name in the Linux source tree (riscv, arm64)
#   VOS_CMAKE_TOOLCHAIN  the CMake toolchain file
#   VOS_LLVM_TARGET   the LLVM back end that programs running on vOS need (RISCV, AArch64)

VOS_ARCH="${VOS_ARCH:-riscv64}"
case "${VOS_ARCH}" in
    riscv64)
        VOS_TRIPLE=riscv64-unknown-linux-musl
        VOS_ARCH_FLAGS=(-march=rv64gc -mabi=lp64d -mcmodel=medany)
        VOS_TAG=rv64
        VOS_OUT="${ROOT_DIR}/build"
        VOS_LINUX_ARCH=riscv
        VOS_LLVM_TARGET=RISCV
        ;;
    aarch64)
        VOS_TRIPLE=aarch64-unknown-linux-musl
        # Inline atomics: the sysroot's compiler-rt has no outline-atomics helpers.
        VOS_ARCH_FLAGS=(-mno-outline-atomics)
        VOS_TAG=aarch64
        VOS_OUT="${ROOT_DIR}/build/aarch64"
        VOS_LINUX_ARCH=arm64
        VOS_LLVM_TARGET=AArch64
        ;;
    *)
        echo "unknown VOS_ARCH ${VOS_ARCH}" >&2
        exit 1
        ;;
esac
if [ "${VOS_ARCH}" = riscv64 ]; then
    VOS_SYSROOT="${VOS_SYSROOT:-${ROOT_DIR}/sysroot}"
else
    VOS_SYSROOT="${VOS_SYSROOT:-${VOS_OUT}/sysroot}"
fi
VOS_TARGET_FLAGS=(--target="${VOS_TRIPLE}" "${VOS_ARCH_FLAGS[@]}")
VOS_CMAKE_TOOLCHAIN="${ROOT_DIR}/toolchain/vos-${VOS_ARCH}.cmake"
export VOS_ARCH VOS_SYSROOT
