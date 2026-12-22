#!/bin/bash
# FILE: toolchain/build_builtins.sh
# Cross-compile LLVM compiler-rt builtins (RV64 / lp64d) into vOS sysroot/usr/lib

set -euo pipefail

LLVM_TAG="llvmorg-19.1.7"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
WORK_DIR="${ROOT_DIR}/build/third_party"
CRT_REPO="${WORK_DIR}/llvm-compiler-rt"
OBJ_DIR="${WORK_DIR}/builtins-obj"
SYSROOT_LIB="${ROOT_DIR}/sysroot/usr/lib"

if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
else
    LLVM_BIN="$(dirname "$(command -v clang)")"
fi

CC="${LLVM_BIN}/clang"
AR="${LLVM_BIN}/llvm-ar"

CFLAGS=(
    --target=riscv64-unknown-linux-musl
    -march=rv64gc -mabi=lp64d -mcmodel=medany
    -O2 -fno-stack-protector -ffreestanding -nostdinc
    -isystem "${ROOT_DIR}/sysroot/usr/include"
    -D__riscv_xlen=64
)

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
    riscv/fp_mode.c
    addtf3.c subtf3.c multf3.c divtf3.c comparetf2.c
    extenddftf2.c extendsftf2.c trunctfdf2.c trunctfsf2.c
    floatsitf.c floatunsitf.c floatditf.c floatunditf.c
    fixtfsi.c fixunstfsi.c fixtfdi.c fixunstfdi.c
    powitf2.c
    ashlti3.c ashrti3.c lshrti3.c
    multi3.c divti3.c udivti3.c modti3.c umodti3.c udivmodti4.c
    clzdi2.c ctzdi2.c popcountdi2.c bswapdi2.c bswapsi2.c
)

echo "==> Compiling ${#SRCS[@]} compiler-rt builtins for RV64"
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
