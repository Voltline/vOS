#!/bin/bash
# FILE: toolchain/build_builtins.sh
# Cross-compile LLVM compiler-rt builtins into the vOS sysroot (VOS_ARCH: riscv64 or aarch64)

set -euo pipefail

LLVM_TAG="llvmorg-19.1.7"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
WORK_DIR="${ROOT_DIR}/build/third_party"
CRT_REPO="${WORK_DIR}/llvm-compiler-rt"
VOS_ARCH="${VOS_ARCH:-riscv64}"
if [ "${VOS_ARCH}" = "riscv64" ]; then
    OBJ_DIR="${WORK_DIR}/builtins-obj"
    SYSROOT="${ROOT_DIR}/sysroot"
else
    OBJ_DIR="${WORK_DIR}/builtins-obj-${VOS_ARCH}"
    SYSROOT="${ROOT_DIR}/build/${VOS_ARCH}/sysroot"
fi
SYSROOT_LIB="${SYSROOT}/usr/lib"

if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
else
    LLVM_BIN="$(dirname "$(command -v clang)")"
fi

CC="${LLVM_BIN}/clang"
AR="${LLVM_BIN}/llvm-ar"

case "${VOS_ARCH}" in
    riscv64) CFLAGS=(--target=riscv64-unknown-linux-musl -march=rv64gc -mabi=lp64d -mcmodel=medany -D__riscv_xlen=64) ;;
    aarch64) CFLAGS=(--target=aarch64-unknown-linux-musl -mno-outline-atomics) ;;
    *) echo "unknown VOS_ARCH ${VOS_ARCH}" >&2; exit 1 ;;
esac
CFLAGS+=(-O2 -fno-stack-protector -ffreestanding -nostdinc -isystem "${SYSROOT}/usr/include")

mkdir -p "${WORK_DIR}" "${OBJ_DIR}" "${SYSROOT_LIB}"

if [ ! -d "${CRT_REPO}/compiler-rt/lib/builtins" ]; then
    echo "==> Sparse-cloning compiler-rt/lib/builtins (${LLVM_TAG})"
    rm -rf "${CRT_REPO}"
    git clone --depth 1 --filter=blob:none --sparse --branch "${LLVM_TAG}" \
        https://github.com/llvm/llvm-project.git "${CRT_REPO}"
    git -C "${CRT_REPO}" sparse-checkout set compiler-rt/lib/builtins
fi

BUILTINS_DIR="${CRT_REPO}/compiler-rt/lib/builtins"

# Core RV64 quad-precision (IEEE 754 binary128 / long double) and 128-bit integer builtins
SRCS=(
    ${VOS_ARCH/riscv64/riscv}/fp_mode.c
    addtf3.c subtf3.c multf3.c divtf3.c comparetf2.c
    extenddftf2.c extendsftf2.c trunctfdf2.c trunctfsf2.c
    floatsitf.c floatunsitf.c floatditf.c floatunditf.c
    fixtfsi.c fixunstfsi.c fixtfdi.c fixunstfdi.c
    powitf2.c
    ashlti3.c ashrti3.c lshrti3.c
    multi3.c divti3.c udivti3.c modti3.c umodti3.c udivmodti4.c
    clzdi2.c ctzdi2.c popcountdi2.c bswapdi2.c bswapsi2.c
)
# __clear_cache(), for code written at run time: AArch64 does the cache maintenance in user mode
if [ "${VOS_ARCH}" = "aarch64" ]; then
    SRCS+=(clear_cache.c)
fi

echo "==> Compiling ${#SRCS[@]} compiler-rt builtins for ${VOS_ARCH}"
OBJS=()
for src in "${SRCS[@]}"; do
    obj="${OBJ_DIR}/$(basename "${src%.c}").o"
    "${CC}" "${CFLAGS[@]}" -I"${BUILTINS_DIR}" -c "${BUILTINS_DIR}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

OUT_LIB="${SYSROOT_LIB}/libclang_rt.builtins.a"
rm -f "${OUT_LIB}"
"${AR}" rcs "${OUT_LIB}" "${OBJS[@]}"

echo "==> Built ${OUT_LIB}:"
ls -lh "${OUT_LIB}"
