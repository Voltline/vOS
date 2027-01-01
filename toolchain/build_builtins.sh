#!/bin/bash
# FILE: toolchain/build_builtins.sh
# Cross-compile LLVM compiler-rt builtins into the vOS sysroot (VOS_ARCH: riscv64 or aarch64)

set -euo pipefail

LLVM_TAG="llvmorg-19.1.7"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
CRT_REPO="${WORK_DIR}/llvm-compiler-rt"
SYSROOT="${VOS_SYSROOT}"
if [ "${VOS_ARCH}" = "riscv64" ]; then
    OBJ_DIR="${WORK_DIR}/builtins-obj"
else
    OBJ_DIR="${WORK_DIR}/builtins-obj-${VOS_ARCH}"
fi
SYSROOT_LIB="${SYSROOT}/usr/lib"

CC="${VOS_LLVM_BIN}/clang"
AR="${VOS_AR}"
RESOURCE_INC="$("${CC}" -print-resource-dir)/include"

case "${VOS_ARCH}" in
    riscv64) CFLAGS=(--target=riscv64-unknown-linux-musl -march=rv64gc -mabi=lp64d -mcmodel=medany -D__riscv_xlen=64) ;;
    aarch64) CFLAGS=(--target=aarch64-unknown-linux-musl -mno-outline-atomics) ;;
    *) echo "unknown VOS_ARCH ${VOS_ARCH}" >&2; exit 1 ;;
esac
CFLAGS+=(--sysroot="${SYSROOT}" -O2 -fno-stack-protector -ffreestanding -nostdinc -isystem "${SYSROOT}/usr/include" -idirafter "${RESOURCE_INC}")

mkdir -p "${WORK_DIR}" "${OBJ_DIR}" "${SYSROOT_LIB}"

if [ ! -d "${CRT_REPO}/compiler-rt/lib/builtins" ]; then
    echo "==> Sparse-cloning compiler-rt/lib/builtins (${LLVM_TAG})"
    rm -rf "${CRT_REPO}"
    git clone --depth 1 --filter=blob:none --sparse --branch "${LLVM_TAG}" \
        "$(vos_mirror_url https://github.com/llvm/llvm-project.git)" "${CRT_REPO}"
    git -C "${CRT_REPO}" sparse-checkout set compiler-rt/lib/builtins
fi

BUILTINS_DIR="${CRT_REPO}/compiler-rt/lib/builtins"

# Core RV64 quad-precision (IEEE 754 binary128 / long double) and 128-bit integer builtins, and
# complex multiplication and division, which C code with _Complex operands calls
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
    mulsc3.c muldc3.c multc3.c divsc3.c divdc3.c divtc3.c
)
# __clear_cache(), for code written at run time (PCRE2's JIT, for one): AArch64 does the cache
# maintenance in user mode, RISC-V asks the kernel with the riscv_flush_icache system call
SRCS+=(clear_cache.c)
# On RISC-V, clear_cache.c takes the system call's number from <linux/unistd.h>. The sysroot has no
# Linux headers, so a header of its own gives it vOS's number (kernel/include/syscall.h), which is
# Linux's.
if [ "${VOS_ARCH}" = "riscv64" ]; then
    mkdir -p "${OBJ_DIR}/include/linux"
    echo '#define __NR_riscv_flush_icache 259' > "${OBJ_DIR}/include/linux/unistd.h"
    CFLAGS+=(-I"${OBJ_DIR}/include")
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
