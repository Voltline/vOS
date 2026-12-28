#!/bin/bash
# FILE: toolchain/build_xz.sh
# Cross-compile xz/liblzma 5.6.3 (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=5.6.3
SHA256=db0590629b6f0fa36e74aea5f9731dc6f8df068ce7b7bafa45301832a5eebc3a
SRC="${THIRD_PARTY}/xz-${VER}"
TAR="${SRC}.tar.xz"
BUILD="${THIRD_PARTY}/xz-${VOS_TAG}-build"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/tukaani-project/xz/releases/download/v${VER}/xz-${VER}.tar.xz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xJf "${TAR}" -C "${THIRD_PARTY}"

mkdir -p "${BUILD}"
(
    cd "${BUILD}"
    if [ ! -f Makefile ]; then
        CC="${ROOT_DIR}/toolchain/vos-cc" \
        AR="${VOS_AR}" \
        RANLIB="${VOS_RANLIB}" \
        STRIP="${VOS_STRIP}" \
        CFLAGS="-O2 -fPIC" \
        "${SRC}/configure" \
            --host="${VOS_TRIPLE}" \
            --build="$(vos_build_triple)" \
            --prefix="${SYSROOT_USR}" \
            --disable-shared \
            --enable-static \
            --disable-xz \
            --disable-xzdec \
            --disable-lzmadec \
            --disable-lzmainfo \
            --disable-scripts \
            --disable-doc \
            --disable-nls \
            > "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
    fi
    make -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
    make install >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
)
test -f "${SYSROOT_USR}/lib/liblzma.a"
test -f "${SYSROOT_USR}/include/lzma.h"
echo "==> xz/liblzma ${VER} installed in ${SYSROOT_USR}"
