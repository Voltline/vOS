#!/bin/bash
# FILE: toolchain/build_harfbuzz.sh
# Cross-compile HarfBuzz 10.2.0 (static, -fPIC) with FreeType integration for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=10.2.0
SHA256=620e3468faec2ea8685d32c46a58469b850ef63040b3565cde05959825b48227
SRC="${THIRD_PARTY}/harfbuzz-${VER}"
TAR="${SRC}.tar.xz"
BUILD="${THIRD_PARTY}/harfbuzz-${VOS_TAG}-build"
CMAKE_SYS_PROC="riscv64"
[ "${VOS_ARCH}" = "aarch64" ] && CMAKE_SYS_PROC="aarch64"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/harfbuzz/harfbuzz/releases/download/${VER}/harfbuzz-${VER}.tar.xz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xJf "${TAR}" -C "${THIRD_PARTY}"

rm -rf "${BUILD}"
mkdir -p "${BUILD}"
cmake -G Ninja -S "${SRC}" -B "${BUILD}" \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR="${CMAKE_SYS_PROC}" \
    -DCMAKE_C_COMPILER="${ROOT_DIR}/toolchain/vos-cc" \
    -DCMAKE_CXX_COMPILER="${ROOT_DIR}/toolchain/vos-cxx" \
    -DCMAKE_AR="${VOS_AR}" \
    -DCMAKE_RANLIB="${VOS_RANLIB}" \
    -DCMAKE_C_FLAGS="-O2 -fPIC" \
    -DCMAKE_CXX_FLAGS="-O2 -fPIC -fno-exceptions -fno-rtti -fno-threadsafe-statics -DHB_NO_PRAGMA_GCC_DIAGNOSTIC_ERROR" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DBUILD_SHARED_LIBS=OFF \
    -DHB_HAVE_FREETYPE=ON \
    -DFREETYPE_INCLUDE_DIRS="${SYSROOT_USR}/include/freetype2" \
    -DFREETYPE_LIBRARY="${SYSROOT_USR}/lib/libfreetype.a" \
    -DHB_HAVE_GLIB=OFF \
    -DHB_HAVE_ICU=OFF \
    -DHB_HAVE_GOBJECT=OFF \
    -DHB_HAVE_CAIRO=OFF \
    -DHB_BUILD_TESTS=OFF \
    -DHB_BUILD_UTILS=OFF \
    -DHB_BUILD_SUBSET=OFF \
    -DHB_BUILD_BENCHMARKS=OFF \
    -DHB_BUILD_DOCS=OFF \
    > "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
cmake --build "${BUILD}" -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
cmake --install "${BUILD}" >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }

cat > "${SYSROOT_USR}/lib/pkgconfig/harfbuzz.pc" <<EOF
prefix=${SYSROOT_USR}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: harfbuzz
Description: HarfBuzz text shaping library
Version: ${VER}
Requires.private: freetype2
Libs: -L\${libdir} -lharfbuzz
Cflags: -I\${includedir}/harfbuzz
EOF

test -f "${SYSROOT_USR}/lib/libharfbuzz.a"
test -f "${SYSROOT_USR}/include/harfbuzz/hb.h"
echo "==> HarfBuzz ${VER} installed in ${SYSROOT_USR}"
