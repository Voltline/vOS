#!/bin/bash
# FILE: toolchain/build_libwebp.sh
# Cross-compile libwebp 1.5.0 (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=1.5.0
SHA256=668c9aba45565e24c27e17f7aaf7060a399f7f31dba6c97a044e1feacb930f37
SRC="${THIRD_PARTY}/libwebp-${VER}"
TAR="${SRC}.tar.gz"
BUILD="${THIRD_PARTY}/libwebp-${VOS_TAG}-build"
CMAKE_SYS_PROC="riscv64"
[ "${VOS_ARCH}" = "aarch64" ] && CMAKE_SYS_PROC="aarch64"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/webmproject/libwebp/archive/refs/tags/v${VER}.tar.gz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xzf "${TAR}" -C "${THIRD_PARTY}"

rm -rf "${BUILD}"
mkdir -p "${BUILD}"
cmake -G Ninja -S "${SRC}" -B "${BUILD}" \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR="${CMAKE_SYS_PROC}" \
    -DCMAKE_C_COMPILER="${ROOT_DIR}/toolchain/vos-cc" \
    -DCMAKE_AR="${VOS_AR}" \
    -DCMAKE_RANLIB="${VOS_RANLIB}" \
    -DCMAKE_C_FLAGS="-O2 -fPIC" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DBUILD_SHARED_LIBS=OFF \
    -DWEBP_ENABLE_SIMD=OFF \
    -DWEBP_BUILD_ANIM_UTILS=OFF \
    -DWEBP_BUILD_CWEBP=OFF \
    -DWEBP_BUILD_DWEBP=OFF \
    -DWEBP_BUILD_GIF2WEBP=OFF \
    -DWEBP_BUILD_IMG2WEBP=OFF \
    -DWEBP_BUILD_VWEBP=OFF \
    -DWEBP_BUILD_WEBPINFO=OFF \
    -DWEBP_BUILD_LIBWEBPMUX=OFF \
    -DWEBP_BUILD_WEBPMUX=OFF \
    -DWEBP_BUILD_EXTRAS=OFF \
    -DWEBP_BUILD_FUZZTEST=OFF \
    > "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
cmake --build "${BUILD}" -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
cmake --install "${BUILD}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }

cat > "${SYSROOT_USR}/lib/pkgconfig/libwebp.pc" <<EOF
prefix=${SYSROOT_USR}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: libwebp
Description: Library for the WebP graphics format
Version: ${VER}
Libs: -L\${libdir} -lwebp
Libs.private: -lsharpyuv -lm
Cflags: -I\${includedir}
EOF

test -f "${SYSROOT_USR}/lib/libwebp.a"
test -f "${SYSROOT_USR}/include/webp/decode.h"
echo "==> libwebp ${VER} installed in ${SYSROOT_USR}"
