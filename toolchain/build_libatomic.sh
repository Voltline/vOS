#!/bin/bash
# FILE: toolchain/build_libatomic.sh
# libatomic for the vOS sysroot (VOS_ARCH): compiler-rt's atomic.c, the generic __atomic_*
# functions for sizes the CPU has no atomic instructions for. Most programs need none of them,
# since clang inlines the rest; this is for the build systems that link -latomic by name (Rust
# crates such as jemalloc's do on RISC-V). Uses the compiler-rt sources build_builtins.sh fetched.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
BUILTINS_DIR="${WORK_DIR}/llvm-compiler-rt/compiler-rt/lib/builtins"
OBJ="${WORK_DIR}/libatomic-${VOS_TAG}.o"
OUT_LIB="${VOS_SYSROOT}/usr/lib/libatomic.a"

if [ ! -f "${BUILTINS_DIR}/atomic.c" ]; then
    echo "build_libatomic.sh: ${BUILTINS_DIR}/atomic.c is missing; run build_builtins.sh first" >&2
    exit 1
fi
# -fno-builtin: atomic.c defines the __atomic_* functions, which clang would otherwise expand.
"${ROOT_DIR}/toolchain/vos-cc" -O2 -fno-builtin -I"${BUILTINS_DIR}" -c "${BUILTINS_DIR}/atomic.c" -o "${OBJ}"
rm -f "${OUT_LIB}"
"${VOS_AR}" rcs "${OUT_LIB}" "${OBJ}"
echo "==> Built ${OUT_LIB}"
