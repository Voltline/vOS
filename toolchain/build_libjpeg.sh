#!/bin/bash
# FILE: toolchain/build_libjpeg.sh
# Cross-compile libjpeg-turbo 3.1.0 (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=3.1.0
SHA256=9564c72b1dfd1d6fe6274c5f95a8d989b59854575d4bbee44ade7bc17aa9bc93
SRC="${THIRD_PARTY}/libjpeg-turbo-${VER}"
TAR="${SRC}.tar.gz"
BUILD="${THIRD_PARTY}/libjpeg-turbo-${VOS_TAG}-build"
CMAKE_SYS_PROC="riscv64"
[ "${VOS_ARCH}" = "aarch64" ] && CMAKE_SYS_PROC="aarch64"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/${VER}/libjpeg-turbo-${VER}.tar.gz" -o "${TAR}.part"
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
    -DENABLE_SHARED=OFF \
    -DENABLE_STATIC=ON \
    -DWITH_SIMD=OFF \
    -DWITH_TURBOJPEG=OFF \
    -DWITH_JAVA=OFF \
    > "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
cmake --build "${BUILD}" -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
cmake --install "${BUILD}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }

cat > "${SYSROOT_USR}/lib/pkgconfig/libjpeg.pc" <<EOF
prefix=${SYSROOT_USR}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: libjpeg
Description: A SIMD-accelerated JPEG codec that provides the libjpeg API
Version: ${VER}
Libs: -L\${libdir} -ljpeg
Cflags: -I\${includedir}
EOF

test -f "${SYSROOT_USR}/lib/libjpeg.a"
test -f "${SYSROOT_USR}/include/jpeglib.h"
echo "==> libjpeg-turbo ${VER} installed in ${SYSROOT_USR}"
