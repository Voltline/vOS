#!/bin/bash
# FILE: toolchain/build_debug.sh
# Cross-compile the debugging tools for vOS (VOS_ARCH) into <out>/debug-bin: strace, and gdb with
# gdbserver. Both need the Linux user-space API headers, which are installed from the kernel
# source into <out>/linux-headers (not the sysroot, whose few hand-written linux/ headers serve
# BusyBox).

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"
VOS_CXX="${ROOT_DIR}/toolchain/vos-cxx"
OUT_BIN="${VOS_OUT}/debug-bin"
LINUX_HEADERS="${VOS_OUT}/linux-headers/include"
JOBS="${JOBS:-8}"
GNU_MIRROR="${GNU_MIRROR:-https://ftp.gnu.org/gnu}"
AR="/opt/homebrew/opt/llvm/bin/llvm-ar"
RANLIB="/opt/homebrew/opt/llvm/bin/llvm-ranlib"
STRIP="/opt/homebrew/opt/llvm/bin/llvm-strip"
HOST="${VOS_TRIPLE}"

LINUX_VER=6.12
LINUX_SHA256=b1a2562be56e42afb3f8489d4c2a7ac472ac23098f1ef1c1e40da601f54625eb
STRACE_VER=6.12
STRACE_SHA256=c47da93be45b6055f4dc741d7f20efaf50ca10160a5b100c109b294fd9c0bdfe
GMP_VER=6.3.0
GMP_SHA256=a3c2b80201b89e68616f4ad30bc66aee4927c3ce50e33929ca819d5c43538898
MPFR_VER=4.2.1
MPFR_SHA256=277807353a6726978996945af13e52829e3abd7a9a5b7fb2793894e18f1fcbb2
GDB_VER=15.2
GDB_SHA256=83350ccd35b5b5a0cba6b334c41294ea968158c573940904f00b92f76345314d
DEPS="${VOS_OUT}/debug-deps" # Static libraries only gdb uses

# Flags meant for the host compiler must not reach the cross builds.
unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH

# fetch URL FILE SHA256: download once and check the archive.
fetch() {
    if [ ! -f "$2" ]; then
        echo "==> Downloading $1"
        curl -fL "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    echo "$3  $2" | shasum -a 256 -c - > /dev/null
}

# unpack ARCHIVE: extract next to the archive unless done already.
unpack() {
    local dir="${1%.tar.*}"
    [ -d "${dir}" ] || tar -xf "$1" -C "${THIRD_PARTY}"
}

BUILD_TRIPLE="$(uname -m | sed s/arm64/aarch64/)-apple-darwin"
CROSS=(--host="${HOST}" --build="${BUILD_TRIPLE}" CC="${VOS_CC}" AR="${AR}" RANLIB="${RANLIB}")
mkdir -p "${THIRD_PARTY}" "${OUT_BIN}"

# ===== Linux user-space API headers =====
LINUX_SRC="${THIRD_PARTY}/linux-${LINUX_VER}"
fetch "https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz" "${LINUX_SRC}.tar.xz" "${LINUX_SHA256}"
if [ ! -f "${LINUX_HEADERS}/asm/unistd_64.h" ]; then
    tar -xf "${LINUX_SRC}.tar.xz" -C "${THIRD_PARTY}" "linux-${LINUX_VER}/include/uapi" \
        "linux-${LINUX_VER}/arch/${VOS_LINUX_ARCH}/include/uapi" "linux-${LINUX_VER}/scripts/syscall.tbl"
    python3 "${ROOT_DIR}/toolchain/install_linux_headers.py" "${LINUX_SRC}" "${LINUX_HEADERS}" "${LINUX_VER}" \
        "${VOS_LINUX_ARCH}"
fi

# ===== strace =====
STRACE_SRC="${THIRD_PARTY}/strace-${STRACE_VER}"
fetch "https://github.com/strace/strace/releases/download/v${STRACE_VER}/strace-${STRACE_VER}.tar.xz" \
    "${STRACE_SRC}.tar.xz" "${STRACE_SHA256}"
unpack "${STRACE_SRC}.tar.xz"
mkdir -p "${STRACE_SRC}/${VOS_TAG}"
(
    cd "${STRACE_SRC}/${VOS_TAG}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --enable-mpers=no --disable-gcc-Werror \
        CFLAGS=-O2 CPPFLAGS="-I${LINUX_HEADERS}"
    make -j "${JOBS}" -C src
    cp src/strace "${OUT_BIN}/strace"
)

# ===== GMP (static, for gdb) =====
GMP_SRC="${THIRD_PARTY}/gmp-${GMP_VER}"
fetch "${GNU_MIRROR}/gmp/gmp-${GMP_VER}.tar.xz" "${GMP_SRC}.tar.xz" "${GMP_SHA256}"
unpack "${GMP_SRC}.tar.xz"
if [ ! -f "${DEPS}/lib/libgmp.a" ]; then
    mkdir -p "${GMP_SRC}/${VOS_TAG}"
    (
        cd "${GMP_SRC}/${VOS_TAG}"
        ../configure "${CROSS[@]}" --prefix="${DEPS}" --disable-shared --enable-static --disable-assembly \
            CFLAGS=-O2
        make -j "${JOBS}"
        make install > /dev/null
    )
fi

# ===== MPFR (static, for gdb) =====
MPFR_SRC="${THIRD_PARTY}/mpfr-${MPFR_VER}"
fetch "${GNU_MIRROR}/mpfr/mpfr-${MPFR_VER}.tar.xz" "${MPFR_SRC}.tar.xz" "${MPFR_SHA256}"
unpack "${MPFR_SRC}.tar.xz"
if [ ! -f "${DEPS}/lib/libmpfr.a" ]; then
    mkdir -p "${MPFR_SRC}/${VOS_TAG}"
    (
        cd "${MPFR_SRC}/${VOS_TAG}"
        ../configure "${CROSS[@]}" --prefix="${DEPS}" --disable-shared --enable-static --with-gmp="${DEPS}" \
            CFLAGS=-O2
        make -j "${JOBS}"
        make install > /dev/null
    )
fi

# ===== gdb and gdbserver =====
GDB_SRC="${THIRD_PARTY}/gdb-${GDB_VER}"
fetch "${GNU_MIRROR}/gdb/gdb-${GDB_VER}.tar.xz" "${GDB_SRC}.tar.xz" "${GDB_SHA256}"
unpack "${GDB_SRC}.tar.xz"
# Clang 20 and later reject casting -1 to an enum in a constant expression, which gdb 15 uses to
# find the underlying type of flag enums. Ask the standard library instead, as gdb 16 does.
grep -q 'vOS: underlying_type' "${GDB_SRC}/gdbsupport/enum-flags.h" || perl -0pi -e \
    's|  DIAGNOSTIC_PUSH\n  DIAGNOSTIC_IGNORE_ENUM_CONSTEXPR_CONVERSION\n  typedef typename\n    integer_for_size<sizeof \(T\), static_cast<bool>\(T \(-1\) < T \(0\)\)>::type\n    type;\n  DIAGNOSTIC_POP\n|  typedef typename std::underlying_type<T>::type type; /* vOS: underlying_type */\n|' \
    "${GDB_SRC}/gdbsupport/enum-flags.h"
mkdir -p "${GDB_SRC}/${VOS_TAG}"
(
    cd "${GDB_SRC}/${VOS_TAG}"
    NCURSES_FLAGS="-I${SYSROOT_USR}/include/ncurses -I${SYSROOT_USR}/include"
    # musl announces a UCS-4 wchar_t in stdc-predef.h, which clang does not include. Without it
    # gdb falls back to a stub iconv that cannot convert identifiers.
    GDB_FLAGS="-O2 -D__STDC_ISO_10646__=201206L -I${LINUX_HEADERS} ${NCURSES_FLAGS}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" CXX="${VOS_CXX}" --target="${HOST}" --prefix=/usr \
        --disable-nls --disable-werror --disable-sim --disable-gprofng --disable-binutils --disable-ld \
        --disable-gas --disable-gold --disable-gprof --disable-libctf --disable-source-highlight \
        --without-python --without-guile --without-expat --without-lzma --without-zstd --without-debuginfod \
        --without-babeltrace --without-intel-pt --without-xxhash --without-libunwind-ia64 --with-system-zlib=no \
        --enable-tui --with-curses --with-gmp="${DEPS}" --with-mpfr="${DEPS}" --disable-inprocess-agent \
        CFLAGS="${GDB_FLAGS}" CXXFLAGS="${GDB_FLAGS}" \
        LDFLAGS="-L${SYSROOT_USR}/lib"
    make -j "${JOBS}" MAKEINFO=true all-gdb all-gdbserver
    cp gdb/gdb "${OUT_BIN}/gdb"
    cp gdbserver/gdbserver "${OUT_BIN}/gdbserver"
)

"${STRIP}" "${OUT_BIN}"/*
ls -lh "${OUT_BIN}"
