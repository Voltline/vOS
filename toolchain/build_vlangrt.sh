#!/bin/bash
# FILE: toolchain/build_vlangrt.sh
# Cross-compile the vLang runtime library (libvlangrt.a) into the vOS sysroot (VOS_ARCH)

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
VLANG_DIR="${VLANG_DIR:-${ROOT_DIR}/../vLang}"
RUNTIME_DIR="${VLANG_DIR}/runtime"
OBJ_DIR="${ROOT_DIR}/build/third_party/vlangrt-obj"
[ "${VOS_ARCH}" = riscv64 ] || OBJ_DIR="${OBJ_DIR}-${VOS_TAG}"
SYSROOT_LIB="${VOS_SYSROOT}/usr/lib"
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

# vLang runtime modules for vOS RV64 musl: the freestanding core (reference counting, strings,
# containers), then the hosted part (cycle collector, formatting, threads, channels, locks and
# timers, OS, networking, and TLS over the sysroot's OpenSSL for the tls and http modules: programs
# that import them link -lssl -lcrypto), and CPU feature checks where the vLang tree has them
SRCS=(
    vlang_rc.c
    vlang_string.c
    vlang_vector.c
    vlang_deque.c
    vlang_map.c
    vlang_cycles.c
    vlang_fmt.c
    vlang_thread.c
    vlang_channel.c
    vlang_sync.c
    vlang_clock.c
    vlang_stdlib.c
    vlang_net.c
    vlang_os.c
    vlang_tls.c
)
# cpu.has and cpu.vector_bytes (vLang's @target_feature and scalable simd<T>); older vLang trees lack it
if [ -f "${RUNTIME_DIR}/vlang_cpu.c" ]; then
    SRCS+=(vlang_cpu.c)
fi

echo "==> Cross-compiling ${#SRCS[@]} vLang runtime modules for vOS RV64"
OBJS=()
for src in "${SRCS[@]}"; do
    obj="${OBJ_DIR}/${src%.c}.o"
    # VLANG_VOS: the spawn pool uses the kernel workqueue and per-task QoS (docs/workqueue.md)
    "${VOS_CC}" -O2 -D_POSIX_C_SOURCE=200809L -DVLANG_VOS -I"${RUNTIME_DIR}" -c "${RUNTIME_DIR}/${src}" -o "${obj}"
    OBJS+=("${obj}")
done

OUT_LIB="${SYSROOT_LIB}/libvlangrt.a"
rm -f "${OUT_LIB}"
"${AR}" rcs "${OUT_LIB}" "${OBJS[@]}"

echo "==> Built ${OUT_LIB}:"
ls -lh "${OUT_LIB}"
