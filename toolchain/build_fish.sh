#!/bin/bash
# FILE: toolchain/build_fish.sh
# Cross-compile PCRE2 (32-bit code units, static) and fish 3.7.1 for vOS (VOS_ARCH). The binaries
# go to <out>/fish-bin and the runtime files (functions, completions) to <out>/fish-root, which the
# disk image takes as /usr/share/fish and /etc/fish.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}"
OUT_BIN="${VOS_OUT}/fish-bin"
OUT_ROOT="${VOS_OUT}/fish-root"
JOBS="${JOBS:-8}"
STRIP="$(command -v /opt/homebrew/opt/llvm/bin/llvm-strip || command -v llvm-strip || command -v strip)"

PCRE2_VER="10.44"
PCRE2_SHA256="d34f02e113cf7193a1ebf2770d3ac527088d485d4e047ed10e5d217c6ef5de96"
FISH_VER="3.7.1"
FISH_SHA256="614c9f5643cd0799df391395fa6bbc3649427bb839722ce3b114d3bbc1a3b250"

# fetch URL FILE SHA256: download once and check the archive.
fetch() {
    if [ ! -f "$2" ]; then
        echo "==> Downloading $1"
        curl -fL "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    echo "$3  $2" | shasum -a 256 -c - > /dev/null
}

mkdir -p "${THIRD_PARTY}"

# ===== 1. PCRE2 =====
PCRE2_SRC="${THIRD_PARTY}/pcre2-${PCRE2_VER}"
PCRE2_BLD="${THIRD_PARTY}/pcre2-${VOS_TAG}-build"
if [ ! -f "${SYSROOT_USR}/lib/libpcre2-32.a" ]; then
    fetch "https://github.com/PCRE2Project/pcre2/releases/download/pcre2-${PCRE2_VER}/pcre2-${PCRE2_VER}.tar.bz2" \
        "${PCRE2_SRC}.tar.bz2" "${PCRE2_SHA256}"
    [ -d "${PCRE2_SRC}" ] || tar -xjf "${PCRE2_SRC}.tar.bz2" -C "${THIRD_PARTY}"
    cmake -S "${PCRE2_SRC}" -B "${PCRE2_BLD}" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
        -DBUILD_SHARED_LIBS=OFF \
        -DPCRE2_BUILD_PCRE2_8=OFF \
        -DPCRE2_BUILD_PCRE2_32=ON \
        -DPCRE2_SUPPORT_JIT=OFF \
        -DPCRE2_BUILD_PCRE2GREP=OFF \
        -DPCRE2_BUILD_TESTS=OFF \
        -DPCRE2_SHOW_REPORT=OFF
    cmake --build "${PCRE2_BLD}" -j "${JOBS}"
    cmake --install "${PCRE2_BLD}" > /dev/null
fi

# ===== 2. fish =====
FISH_SRC="${THIRD_PARTY}/fish-${FISH_VER}"
FISH_BLD="${THIRD_PARTY}/fish-${VOS_TAG}-build"
fetch "https://github.com/fish-shell/fish-shell/releases/download/${FISH_VER}/fish-${FISH_VER}.tar.xz" \
    "${FISH_SRC}.tar.xz" "${FISH_SHA256}"
[ -d "${FISH_SRC}" ] || tar -xJf "${FISH_SRC}.tar.xz" -C "${THIRD_PARTY}"
# CMake 4 rejects two constructs of fish 3.7.
sed -i.orig -e '/cmake_policy(SET CMP0037 OLD)/d' -e '/add_custom_target(test DEPENDS/d' "${FISH_SRC}/cmake/Tests.cmake"
sed -i.orig -e 's/install(SCRIPT CODE/install(CODE/' "${FISH_SRC}/cmake/Install.cmake"

# Checks that need a link step cannot run here (CMake only compiles them), so two results are given.
cmake -S "${FISH_SRC}" -B "${FISH_BLD}" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_FILE}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_INSTALL_SYSCONFDIR=/etc \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DBUILD_DOCS=OFF \
    -DWITH_GETTEXT=OFF \
    -DFISH_USE_SYSTEM_PCRE2=ON \
    -DSYS_PCRE2_LIB="${SYSROOT_USR}/lib/libpcre2-32.a" \
    -DSYS_PCRE2_INCLUDE_DIR="${SYSROOT_USR}/include" \
    -DCURSES_INCLUDE_PATH="${SYSROOT_USR}/include" \
    -DCURSES_LIBRARY="${SYSROOT_USR}/lib/libncurses.a" \
    -DTPUTS_USES_INT_ARG=1 \
    -DHAVE__NL_MSG_CAT_CNTR=0 \
    -DCMAKE_CXX_FLAGS="-DPCRE2_STATIC"
cmake --build "${FISH_BLD}" -j "${JOBS}"

rm -rf "${OUT_ROOT}.new"
DESTDIR="${OUT_ROOT}.new" cmake --install "${FISH_BLD}" > /dev/null
mkdir -p "${OUT_BIN}"
for prog in fish fish_indent fish_key_reader; do
    cp "${FISH_BLD}/${prog}" "${OUT_BIN}/${prog}"
    "${STRIP}" --strip-debug "${OUT_BIN}/${prog}"
done
# Only the runtime files are needed: no binaries, documentation, or the browser-based configuration.
mkdir -p "${OUT_ROOT}.new/keep"
mv "${OUT_ROOT}.new/usr/share/fish" "${OUT_ROOT}.new/etc" "${OUT_ROOT}.new/keep/"
rm -rf "${OUT_ROOT}.new/keep/fish/tools/web_config" "${OUT_ROOT}.new/keep/fish/man" "${OUT_ROOT}.new/keep/fish/groff"
rm -rf "${OUT_ROOT}"
mv "${OUT_ROOT}.new/keep" "${OUT_ROOT}"
rm -rf "${OUT_ROOT}.new"

echo "==> Built fish ${FISH_VER}:"
ls -lh "${OUT_BIN}"
