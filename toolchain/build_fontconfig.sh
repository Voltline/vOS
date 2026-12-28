#!/bin/bash
# FILE: toolchain/build_fontconfig.sh
# Cross-compile fontconfig 2.15.0 (static, -fPIC) against sysroot FreeType and expat for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=2.15.0
SHA256=63a0658d0e06e0fa886106452b58ef04f21f58202ea02a94c39de0d3335d7c0e
SRC="${THIRD_PARTY}/fontconfig-${VER}"
TAR="${SRC}.tar.xz"
BUILD="${THIRD_PARTY}/fontconfig-${VOS_TAG}-build"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://www.freedesktop.org/software/fontconfig/release/fontconfig-${VER}.tar.xz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xJf "${TAR}" -C "${THIRD_PARTY}"

rm -rf "${BUILD}"
mkdir -p "${BUILD}"
(
    cd "${BUILD}"
    CC="${ROOT_DIR}/toolchain/vos-cc" \
    AR="${VOS_AR}" \
    RANLIB="${VOS_RANLIB}" \
    STRIP="${VOS_STRIP}" \
    CFLAGS="-O2 -fPIC -I${SYSROOT_USR}/include -I${SYSROOT_USR}/include/freetype2" \
    LDFLAGS="-L${SYSROOT_USR}/lib" \
    FREETYPE_CFLAGS="-I${SYSROOT_USR}/include/freetype2" \
    FREETYPE_LIBS="-L${SYSROOT_USR}/lib -lfreetype" \
    EXPAT_CFLAGS="-I${SYSROOT_USR}/include" \
    EXPAT_LIBS="-L${SYSROOT_USR}/lib -lexpat" \
    ac_cv_func_getprogname=no \
    "${SRC}/configure" \
        --host="${VOS_TRIPLE}" \
        --build="$(vos_build_triple)" \
        --prefix="${SYSROOT_USR}" \
        --sysconfdir=/etc \
        --localstatedir=/var \
        --with-default-fonts=/usr/share/fonts \
        --with-cache-dir=/var/cache/fontconfig \
        --disable-shared \
        --enable-static \
        --disable-docs \
        --disable-nls \
        --disable-cache-build \
        --with-expat="${SYSROOT_USR}" \
        --without-pkgconfigdir \
        > "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
    make -j"${JOBS}" -C src >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
    make -C src install-libLTLIBRARIES >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
    mkdir -p "${SYSROOT_USR}/include/fontconfig"
    cp "${SRC}/fontconfig/"*.h "${SYSROOT_USR}/include/fontconfig/"
    if [ -f "fontconfig/fontconfig.h" ]; then
        cp "fontconfig/fontconfig.h" "${SYSROOT_USR}/include/fontconfig/"
    fi
)

cat > "${SYSROOT_USR}/lib/pkgconfig/fontconfig.pc" <<EOF
prefix=${SYSROOT_USR}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: Fontconfig
Description: Font configuration and customization library
Version: ${VER}
Requires.private: freetype2, expat
Libs: -L\${libdir} -lfontconfig
Cflags: -I\${includedir}
EOF

test -f "${SYSROOT_USR}/lib/libfontconfig.a"
test -f "${SYSROOT_USR}/include/fontconfig/fontconfig.h"
echo "==> fontconfig ${VER} installed in ${SYSROOT_USR}"
