#!/bin/bash
# FILE: toolchain/build_l25rt.sh
# Cross-compile L25 runtime library (libl25rt.a) for vOS RV64 musl sysroot

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
if [ -n "${VLANG_DIR:-}" ]; then
    L25_DIR="${VLANG_DIR}"
elif [ -d "${ROOT_DIR}/../vLang/runtime" ]; then
    L25_DIR="${ROOT_DIR}/../vLang"
else
    L25_DIR="${L25_DIR:-${ROOT_DIR}/../L25-Compiler}"
fi
RUNTIME_DIR="${L25_DIR}/runtime"
OBJ_DIR="${ROOT_DIR}/build/third_party/l25rt-obj"
SYSROOT_LIB="${ROOT_DIR}/sysroot/usr/lib"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"

if [ -x /opt/homebrew/opt/llvm/bin/llvm-ar ]; then
    AR="/opt/homebrew/opt/llvm/bin/llvm-ar"
else
    AR="$(command -v llvm-ar || command -v ar)"
fi

if [ ! -d "${RUNTIME_DIR}" ]; then
    echo "Error: L25 runtime directory not found at ${RUNTIME_DIR}" >&2
    echo "Set L25_DIR=/path/to/L25-Compiler to specify its location." >&2
    exit 1
fi

mkdir -p "${OBJ_DIR}" "${SYSROOT_LIB}"

# Core single-process runtime modules compatible with vOS RV64 musl
SRCS=(
    l25_vector.c
    l25_map.c
    l25_gc.c
    l25_deque.c
    l25_queue.c
    l25_clock.c
    l25_stdlib.c
    l25_string.c
    l25_os.c
)

echo "==> Cross-compiling ${#SRCS[@]} L25 runtime modules for vOS RV64"
OBJS=()
for src in "${SRCS[@]}"; do
    obj="${OBJ_DIR}/${src%.c}.o"
    "${VOS_CC}" -O2 -D_POSIX_C_SOURCE=200809L -I"${RUNTIME_DIR}" -c "${RUNTIME_DIR}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

STUB_OBJ="${OBJ_DIR}/l25_vos_stubs.o"
"${VOS_CC}" -O2 -c "${ROOT_DIR}/toolchain/l25_vos_stubs.c" -o "${STUB_OBJ}"
OBJS+=("${STUB_OBJ}")

OUT_LIB="${SYSROOT_LIB}/libl25rt.a"
rm -f "${OUT_LIB}"
"${AR}" rcs "${OUT_LIB}" "${OBJS[@]}"

echo "==> Built ${OUT_LIB}:"
ls -lh "${OUT_LIB}"
