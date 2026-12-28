#!/bin/bash
# FILE: toolchain/build_freetype.sh
# Cross-compile FreeType for vOS (VOS_ARCH) as a static library in the sysroot, and unpack the
# DejaVu fonts that the disk image ships in /usr/share/fonts/dejavu (build/fonts/dejavu).
# FreeType is built without zlib, bzip2, libpng, Brotli, and HarfBuzz: plain TrueType and
# OpenType files need none of them.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

FT_VER=2.13.3
FT_SHA256=0550350666d427c74daeb85d5ac7bb353acba5f76956395995311a9c6f063289
FT_SRC="${THIRD_PARTY}/freetype-${FT_VER}"
FT_BUILD="${THIRD_PARTY}/freetype-${VOS_TAG}-build"

DEJAVU_VER=2.37
DEJAVU_SHA256=fa9ca4d13871dd122f61258a80d01751d603b4d3ee14095d65453b4e846e17d7
DEJAVU_TAR="${THIRD_PARTY}/dejavu-fonts-ttf-${DEJAVU_VER}.tar.bz2"
FONTS_OUT="${ROOT_DIR}/build/fonts/dejavu"
FONTS=(DejaVuSans.ttf DejaVuSans-Bold.ttf DejaVuSansMono.ttf DejaVuSansMono-Bold.ttf)

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}"

fetch() { # url file sha256
    if [ ! -f "$2" ]; then
        echo "==> Downloading $(basename "$2")"
        curl -fL --retry 4 --retry-delay 2 --retry-all-errors "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    echo "$3  $2" | shasum -a 256 -c - > /dev/null
}

fetch "https://download.savannah.gnu.org/releases/freetype/freetype-${FT_VER}.tar.xz" \
    "${FT_SRC}.tar.xz" "${FT_SHA256}"
fetch "https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_${DEJAVU_VER//./_}/dejavu-fonts-ttf-${DEJAVU_VER}.tar.bz2" \
    "${DEJAVU_TAR}" "${DEJAVU_SHA256}"
[ -d "${FT_SRC}" ] || tar -xJf "${FT_SRC}.tar.xz" -C "${THIRD_PARTY}"

if [ ! -f "${FT_BUILD}/build.ninja" ]; then
    cmake -S "${FT_SRC}" -B "${FT_BUILD}" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" -DCMAKE_MAKE_PROGRAM="$(command -v ninja)" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DBUILD_SHARED_LIBS=OFF \
        -DFT_DISABLE_ZLIB=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON \
        -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BROTLI=ON \
        > "${FT_BUILD}.log" 2>&1 || { tail -40 "${FT_BUILD}.log"; exit 1; }
fi
ninja -C "${FT_BUILD}" -j "${JOBS}" > "${FT_BUILD}.log" 2>&1 || { tail -40 "${FT_BUILD}.log"; exit 1; }
ninja -C "${FT_BUILD}" install > /dev/null
test -f "${SYSROOT_USR}/lib/libfreetype.a"
test -f "${SYSROOT_USR}/include/freetype2/ft2build.h"

mkdir -p "${FONTS_OUT}"
tar -xjf "${DEJAVU_TAR}" -C "${FONTS_OUT}" --strip-components=2 \
    "${FONTS[@]/#/dejavu-fonts-ttf-${DEJAVU_VER}/ttf/}"
tar -xjf "${DEJAVU_TAR}" -O "dejavu-fonts-ttf-${DEJAVU_VER}/LICENSE" > "${FONTS_OUT}/LICENSE"
echo "==> FreeType ${FT_VER} in ${SYSROOT_USR}, DejaVu ${DEJAVU_VER} fonts in ${FONTS_OUT}"
