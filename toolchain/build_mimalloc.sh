#!/bin/bash
# FILE: toolchain/build_mimalloc.sh
# Cross-compile mimalloc 2.1.7 as a single static object (<sysroot>/usr/lib/mimalloc.o)
# that overrides musl's malloc/free for native toolchain binaries (clang, llc, lld).

set -euo pipefail

MI_VER="2.1.7"
MI_URL="https://github.com/microsoft/mimalloc/archive/refs/tags/v${MI_VER}.tar.gz"
MI_SHA256="0eed39319f139afde8515010ff59baf24de9e47ea316a315398e8027d198202d"

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
TARBALL="${WORK_DIR}/mimalloc-${MI_VER}.tar.gz"
SRC_DIR="${WORK_DIR}/mimalloc-${MI_VER}"
OUT_OBJ="${VOS_SYSROOT}/usr/lib/mimalloc.o"

mkdir -p "${WORK_DIR}" "$(dirname "${OUT_OBJ}")"

if [ ! -f "${TARBALL}" ]; then
    echo "==> Downloading mimalloc ${MI_VER}"
    curl -fsSL --retry 4 --retry-delay 2 --retry-all-errors -o "${TARBALL}.tmp" "${MI_URL}"
    mv "${TARBALL}.tmp" "${TARBALL}"
fi

ACTUAL_SHA="$(vos_sha256_of "${TARBALL}")"
if [ "${ACTUAL_SHA}" != "${MI_SHA256}" ]; then
    echo "mimalloc SHA-256 mismatch: expected ${MI_SHA256}, got ${ACTUAL_SHA}" >&2
    exit 1
fi

if [ ! -d "${SRC_DIR}" ]; then
    tar -xzf "${TARBALL}" -C "${WORK_DIR}"
    # vOS boots with 512 MiB RAM by default; reserve 64 MiB arenas instead of 1 GiB
    # so the first allocation does not fail a 1 GiB mmap probe.
    python3 -c '
p = "'"${SRC_DIR}/src/options.c"'"
s = open(p).read()
s = s.replace("1024L*1024L, UNINIT, MI_OPTION(arena_reserve)", "64L*1024L, UNINIT, MI_OPTION(arena_reserve)")
open(p, "w").write(s)
'
fi

echo "==> Building mimalloc ${MI_VER} (${VOS_ARCH}) -> ${OUT_OBJ}"
# Compile src/static.c into a single object that overrides standard malloc/free/calloc/realloc.
# Note: do not define MI_SHOW_ERRORS (options.c checks defined(MI_SHOW_ERRORS)).
"${ROOT_DIR}/toolchain/vos-cc" -c -O2 \
    -DMI_OVERRIDE=1 \
    -DMI_MALLOC_OVERRIDE=1 \
    -DMI_STATIC_LIB=1 \
    -DMI_DEBUG=0 \
    -Wno-attribute-alias \
    -I"${SRC_DIR}/include" \
    -I"${SRC_DIR}/src" \
    "${SRC_DIR}/src/static.c" \
    -o "${OUT_OBJ}"

ls -lh "${OUT_OBJ}"
