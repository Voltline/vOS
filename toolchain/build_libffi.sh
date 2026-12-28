#!/bin/bash
# FILE: toolchain/build_libffi.sh
# Cross-compile libffi 3.4.6 (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=3.4.6
SHA256=b0dea9df23c863a7a50e825440f3ebffabd65df1497108e5d437747843895a4e
SRC="${THIRD_PARTY}/libffi-${VER}"
TAR="${SRC}.tar.gz"
BUILD="${THIRD_PARTY}/libffi-${VOS_TAG}-build"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/libffi/libffi/releases/download/v${VER}/libffi-${VER}.tar.gz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xzf "${TAR}" -C "${THIRD_PARTY}"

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
            --libdir="${SYSROOT_USR}/lib" \
            --disable-shared \
            --enable-static \
            --disable-docs \
            --disable-exec-static-tramp \
            > "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
    fi
    make -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
    make install >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
)
# Ensure libffi.a sits in usr/lib even if autotools placed it in usr/lib64.
if [ ! -f "${SYSROOT_USR}/lib/libffi.a" ] && [ -f "${SYSROOT_USR}/lib64/libffi.a" ]; then
    cp "${SYSROOT_USR}/lib64/libffi.a" "${SYSROOT_USR}/lib/libffi.a"
fi
test -f "${SYSROOT_USR}/lib/libffi.a"
test -f "${SYSROOT_USR}/include/ffi.h"
echo "==> libffi ${VER} installed in ${SYSROOT_USR}"
