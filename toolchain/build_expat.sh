#!/bin/bash
# FILE: toolchain/build_expat.sh
# Cross-compile expat 2.6.4 (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=2.6.4
SHA256=a695629dae047055b37d50a0ff4776d1d45d0a4c842cf4ccee158441f55ff7ee
SRC="${THIRD_PARTY}/expat-${VER}"
TAR="${SRC}.tar.xz"
BUILD="${THIRD_PARTY}/expat-${VOS_TAG}-build"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/libexpat/libexpat/releases/download/R_${VER//./_}/expat-${VER}.tar.xz" -o "${TAR}.part"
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
            --without-docbook \
            --without-xmlwf \
            --without-examples \
            --without-tests \
            > "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
    fi
    make -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
    make install >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
)
test -f "${SYSROOT_USR}/lib/libexpat.a"
test -f "${SYSROOT_USR}/include/expat.h"
echo "==> expat ${VER} installed in ${SYSROOT_USR}"
