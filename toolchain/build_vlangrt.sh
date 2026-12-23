#!/bin/bash
# FILE: toolchain/build_vlangrt.sh
# Cross-compile the vLang runtime library (libvlangrt.a) for vOS RV64 musl sysroot

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
VLANG_DIR="${VLANG_DIR:-${ROOT_DIR}/../vLang}"
RUNTIME_DIR="${VLANG_DIR}/runtime"
OBJ_DIR="${ROOT_DIR}/build/third_party/vlangrt-obj"
SYSROOT_LIB="${ROOT_DIR}/sysroot/usr/lib"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"

if [ -x /opt/homebrew/opt/llvm/bin/llvm-ar ]; then
    AR="/opt/homebrew/opt/llvm/bin/llvm-ar"
else
    AR="$(command -v llvm-ar || command -v ar)"
fi

if [ ! -d "${RUNTIME_DIR}" ]; then
    echo "Error: vLang runtime directory not found at ${RUNTIME_DIR}" >&2
    echo "Set VLANG_DIR to the vLang repository." >&2
    exit 1
fi

mkdir -p "${OBJ_DIR}" "${SYSROOT_LIB}"

# vLang runtime modules for vOS RV64 musl (including SMP threads, channels, and networking)
SRCS=(
    vlang_vector.c
    vlang_map.c
    vlang_gc.c
    vlang_deque.c
    vlang_queue.c
    vlang_clock.c
    vlang_stdlib.c
    vlang_string.c
    vlang_os.c
    vlang_thread.c
    vlang_channel.c
    vlang_net.c
)

echo "==> Cross-compiling ${#SRCS[@]} vLang runtime modules for vOS RV64"
OBJS=()
for src in "${SRCS[@]}"; do
    obj="${OBJ_DIR}/${src%.c}.o"
    "${VOS_CC}" -O2 -D_POSIX_C_SOURCE=200809L -I"${RUNTIME_DIR}" -c "${RUNTIME_DIR}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

OUT_LIB="${SYSROOT_LIB}/libvlangrt.a"
rm -f "${OUT_LIB}"
"${AR}" rcs "${OUT_LIB}" "${OBJS[@]}"

echo "==> Built ${OUT_LIB}:"
ls -lh "${OUT_LIB}"
