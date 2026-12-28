#!/bin/bash
# FILE: toolchain/build_zlib.sh
# Cross-compile zlib 1.3.1 (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=1.3.1
SHA256=38ef96b8dfe510d42707d9c781877914792541133e1870841463bfa73f883e32
SRC="${THIRD_PARTY}/zlib-${VER}"
TAR="${SRC}.tar.xz"
BUILD="${THIRD_PARTY}/zlib-${VOS_TAG}-build"
CC_VOS="${ROOT_DIR}/toolchain/vos-cc"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/madler/zlib/releases/download/v${VER}/zlib-${VER}.tar.xz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xJf "${TAR}" -C "${THIRD_PARTY}"

rm -rf "${BUILD}"
mkdir -p "${BUILD}"
OBJS=()
for f in adler32 crc32 deflate infback inffast inflate inftrees trees zutil compress uncompr gzclose gzlib gzread gzwrite; do
    "${CC_VOS}" -O2 -fPIC -D_LARGEFILE64_SOURCE=1 -DHAVE_UNISTD_H=1 -DHAVE_STDARG_H=1 -I"${SRC}" \
        -c "${SRC}/${f}.c" -o "${BUILD}/${f}.o"
    OBJS+=("${BUILD}/${f}.o")
done

rm -f "${SYSROOT_USR}/lib/libz.a"
"${VOS_AR}" rcs "${SYSROOT_USR}/lib/libz.a" "${OBJS[@]}"
cp "${SRC}/zlib.h" "${SRC}/zconf.h" "${SYSROOT_USR}/include/"

cat > "${SYSROOT_USR}/lib/pkgconfig/zlib.pc" <<EOF
prefix=${SYSROOT_USR}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: ${VER}
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF

echo "==> zlib ${VER} installed in ${SYSROOT_USR}"
