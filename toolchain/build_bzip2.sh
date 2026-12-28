#!/bin/bash
# FILE: toolchain/build_bzip2.sh
# Cross-compile bzip2 1.0.8 (static libbz2.a, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"

VER=1.0.8
SHA256=ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269
SRC="${THIRD_PARTY}/bzip2-${VER}"
TAR="${SRC}.tar.gz"
BUILD="${THIRD_PARTY}/bzip2-${VOS_TAG}-build"
CC_VOS="${ROOT_DIR}/toolchain/vos-cc"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 3 "https://sourceware.org/pub/bzip2/bzip2-${VER}.tar.gz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xzf "${TAR}" -C "${THIRD_PARTY}"

rm -rf "${BUILD}"
mkdir -p "${BUILD}"
OBJS=()
for f in blocksort huffman crctable randtable compress decompress bzlib; do
    "${CC_VOS}" -O2 -fPIC -D_FILE_OFFSET_BITS=64 -I"${SRC}" \
        -c "${SRC}/${f}.c" -o "${BUILD}/${f}.o"
    OBJS+=("${BUILD}/${f}.o")
done

rm -f "${SYSROOT_USR}/lib/libbz2.a"
"${VOS_AR}" rcs "${SYSROOT_USR}/lib/libbz2.a" "${OBJS[@]}"
cp "${SRC}/bzlib.h" "${SYSROOT_USR}/include/"

echo "==> bzip2 ${VER} installed in ${SYSROOT_USR}"
