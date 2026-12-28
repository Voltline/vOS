#!/bin/bash
# FILE: toolchain/build_icu.sh
# Cross-compile ICU4C 76.1 (static, -fPIC, static data) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=76.1
VER_US=76_1
VER_DASH=76-1
SHA256=dfacb46bfe4747410472ce3e1144bf28a102feeaa4e3875bac9b4c6cf30f4f3e
SRC="${THIRD_PARTY}/icu"
TAR="${THIRD_PARTY}/icu4c-${VER_US}-src.tgz"
HOST_BUILD="${THIRD_PARTY}/icu-host-build"
BUILD="${THIRD_PARTY}/icu-${VOS_TAG}-build"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/unicode-org/icu/releases/download/release-${VER_DASH}/icu4c-${VER_US}-src.tgz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}/source" ] || tar -xzf "${TAR}" -C "${THIRD_PARTY}"

# Build host tools once (genrb, pkgdata, etc.) needed during cross-compilation.
if [ ! -f "${HOST_BUILD}/config/icucross.mk" ]; then
    rm -rf "${HOST_BUILD}"
    mkdir -p "${HOST_BUILD}"
    (
        cd "${HOST_BUILD}"
        "${SRC}/source/runConfigureICU" MacOSX \
            --enable-static \
            --disable-shared \
            --disable-tests \
            --disable-samples \
            > "${HOST_BUILD}.log" 2>&1 || { tail -50 "${HOST_BUILD}.log"; exit 1; }
        make -j"${JOBS}" >> "${HOST_BUILD}.log" 2>&1 || { tail -50 "${HOST_BUILD}.log"; exit 1; }
    )
fi

rm -rf "${BUILD}"
mkdir -p "${BUILD}"
(
    cd "${BUILD}"
    CC="${ROOT_DIR}/toolchain/vos-cc" \
    CXX="${ROOT_DIR}/toolchain/vos-cxx" \
    AR="${VOS_AR}" \
    RANLIB="${VOS_RANLIB}" \
    STRIP="${VOS_STRIP}" \
    CFLAGS="-O2 -fPIC -DU_USING_ICU_NAMESPACE=0" \
    CXXFLAGS="-O2 -fPIC -std=c++17 -DU_USING_ICU_NAMESPACE=0" \
    "${SRC}/source/configure" \
        --host="${VOS_TRIPLE}" \
        --build="$(vos_build_triple)" \
        --prefix="${SYSROOT_USR}" \
        --with-cross-build="${HOST_BUILD}" \
        --enable-static \
        --disable-shared \
        --disable-tests \
        --disable-samples \
        --disable-extras \
        --disable-tools \
        --disable-dyload \
        --with-data-packaging=static \
        > "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
    make -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
    make install >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
)

test -f "${SYSROOT_USR}/lib/libicuuc.a"
test -f "${SYSROOT_USR}/lib/libicudata.a"
test -f "${SYSROOT_USR}/include/unicode/utypes.h"
echo "==> ICU4C ${VER} installed in ${SYSROOT_USR}"
