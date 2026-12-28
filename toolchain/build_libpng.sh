#!/bin/bash
# FILE: toolchain/build_libpng.sh
# Cross-compile libpng 1.6.44 (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=1.6.44
SHA256=0ef5b633d0c65f780c4fced27ff832998e71478c13b45dfb6e94f23a82f64f7c
SRC="${THIRD_PARTY}/libpng-${VER}"
TAR="${SRC}.tar.gz"
BUILD="${THIRD_PARTY}/libpng-${VOS_TAG}-build"
CMAKE_SYS_PROC="riscv64"
[ "${VOS_ARCH}" = "aarch64" ] && CMAKE_SYS_PROC="aarch64"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/pnggroup/libpng/archive/refs/tags/v${VER}.tar.gz" -o "${TAR}.part"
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
    -DZLIB_INCLUDE_DIR="${SYSROOT_USR}/include" \
    -DZLIB_LIBRARY="${SYSROOT_USR}/lib/libz.a" \
    -DPNG_SHARED=OFF \
    -DPNG_STATIC=ON \
    -DPNG_TESTS=OFF \
    -DPNG_TOOLS=OFF \
    -DPNG_ARM_NEON=off \
    -DPNG_FRAMEWORK=OFF \
    > "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
cmake --build "${BUILD}" -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
cmake --install "${BUILD}" >> "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }

ln -sf libpng16.a "${SYSROOT_USR}/lib/libpng.a"
cat > "${SYSROOT_USR}/lib/pkgconfig/libpng16.pc" <<EOF
prefix=${SYSROOT_USR}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include/libpng16

Name: libpng
Description: Loads and saves PNG files
Version: ${VER}
Requires.private: zlib
Libs: -L\${libdir} -lpng16
Libs.private: -lm -lz
Cflags: -I\${includedir}
EOF
[ -e "${SYSROOT_USR}/lib/pkgconfig/libpng.pc" ] || ln -sf libpng16.pc "${SYSROOT_USR}/lib/pkgconfig/libpng.pc"

test -f "${SYSROOT_USR}/lib/libpng16.a"
test -f "${SYSROOT_USR}/include/png.h"
echo "==> libpng ${VER} installed in ${SYSROOT_USR}"
