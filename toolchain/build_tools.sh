#!/bin/bash
# FILE: toolchain/build_tools.sh
# Cross-compile everyday tools for vOS (VOS_ARCH) into <out>/tools-bin: GNU make, tmux (with a static
# libevent), and htop. They use the static ncurses that build_bash.sh installs.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"
OUT_BIN="${VOS_OUT}/tools-bin"
JOBS="${JOBS:-8}"
GNU_MIRROR="${GNU_MIRROR:-https://ftp.gnu.org/gnu}"
AR="/opt/homebrew/opt/llvm/bin/llvm-ar"
RANLIB="/opt/homebrew/opt/llvm/bin/llvm-ranlib"
STRIP="/opt/homebrew/opt/llvm/bin/llvm-strip"
HOST="${VOS_TRIPLE}"

MAKE_VER=4.4.1
MAKE_SHA256=dd16fb1d67bfab79a72f5e8390735c49e3e8e70b4945a15ab1f81ddb78658fb3
LIBEVENT_VER=2.1.12-stable
LIBEVENT_SHA256=92e6de1be9ec176428fd2367677e61ceffc2ee1cb119035037a27d346b0403bb
TMUX_VER=3.5a
TMUX_SHA256=16216bd0877170dfcc64157085ba9013610b12b082548c7c9542cc0103198951
HTOP_VER=3.3.0
HTOP_SHA256=a69acf9b42ff592c4861010fce7d8006805f0d6ef0e8ee647a6ee6e59b743d5c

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

# Older config.sub scripts know arm64 Macs only as aarch64.
BUILD_TRIPLE="$(uname -m | sed s/arm64/aarch64/)-apple-darwin"
CROSS=(--host="${HOST}" --build="${BUILD_TRIPLE}" CC="${VOS_CC}" AR="${AR}" RANLIB="${RANLIB}")
NCURSES_FLAGS="-I${SYSROOT_USR}/include/ncurses -I${SYSROOT_USR}/include"
mkdir -p "${THIRD_PARTY}" "${OUT_BIN}"

# ===== GNU make =====
MAKE_SRC="${THIRD_PARTY}/make-${MAKE_VER}"
fetch "${GNU_MIRROR}/make/make-${MAKE_VER}.tar.gz" "${MAKE_SRC}.tar.gz" "${MAKE_SHA256}"
unpack "${MAKE_SRC}.tar.gz"
mkdir -p "${MAKE_SRC}/${VOS_TAG}"
(
    cd "${MAKE_SRC}/${VOS_TAG}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --disable-nls --without-guile CFLAGS=-O2
    make -j "${JOBS}"
    cp make "${OUT_BIN}/make"
)

# ===== libevent (static, for tmux) =====
LIBEVENT_SRC="${THIRD_PARTY}/libevent-${LIBEVENT_VER}"
fetch "https://github.com/libevent/libevent/releases/download/release-${LIBEVENT_VER}/libevent-${LIBEVENT_VER}.tar.gz" \
    "${LIBEVENT_SRC}.tar.gz" "${LIBEVENT_SHA256}"
unpack "${LIBEVENT_SRC}.tar.gz"
if [ ! -f "${SYSROOT_USR}/lib/libevent_core.a" ]; then
    mkdir -p "${LIBEVENT_SRC}/${VOS_TAG}"
    (
        cd "${LIBEVENT_SRC}/${VOS_TAG}"
        ../configure "${CROSS[@]}" --prefix="${SYSROOT_USR}" --disable-shared --enable-static \
            --disable-openssl --disable-samples --disable-libevent-regress --disable-debug-mode CFLAGS=-O2
        make -j "${JOBS}"
        make install > /dev/null
    )
fi

# ===== tmux =====
TMUX_SRC="${THIRD_PARTY}/tmux-${TMUX_VER}"
fetch "https://github.com/tmux/tmux/releases/download/${TMUX_VER}/tmux-${TMUX_VER}.tar.gz" "${TMUX_SRC}.tar.gz" "${TMUX_SHA256}"
unpack "${TMUX_SRC}.tar.gz"
mkdir -p "${TMUX_SRC}/${VOS_TAG}"
(
    cd "${TMUX_SRC}/${VOS_TAG}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --sysconfdir=/etc --enable-static \
        CFLAGS="-O2 ${NCURSES_FLAGS}" \
        LIBEVENT_CORE_CFLAGS="-I${SYSROOT_USR}/include" LIBEVENT_CORE_LIBS="-L${SYSROOT_USR}/lib -levent_core" \
        LIBEVENT_CFLAGS="-I${SYSROOT_USR}/include" LIBEVENT_LIBS="-L${SYSROOT_USR}/lib -levent_core" \
        LIBTINFO_CFLAGS="${NCURSES_FLAGS}" LIBTINFO_LIBS="-L${SYSROOT_USR}/lib -lncurses" \
        LIBNCURSES_CFLAGS="${NCURSES_FLAGS}" LIBNCURSES_LIBS="-L${SYSROOT_USR}/lib -lncurses"
    # make does not see a rebuilt libncurses.a; link again when it is newer
    find . -maxdepth 1 -name tmux ! -newer "${SYSROOT_USR}/lib/libncurses.a" -delete
    make -j "${JOBS}"
    cp tmux "${OUT_BIN}/tmux"
)

# ===== htop =====
HTOP_SRC="${THIRD_PARTY}/htop-${HTOP_VER}"
fetch "https://github.com/htop-dev/htop/releases/download/${HTOP_VER}/htop-${HTOP_VER}.tar.xz" "${HTOP_SRC}.tar.xz" "${HTOP_SHA256}"
unpack "${HTOP_SRC}.tar.xz"
# htop reads a process's main thread from /proc/PID/task/PID/stat. vOS has no task directories, so
# fall back to /proc/PID/stat; otherwise every process is dropped from the list.
grep -q 'vOS: no task' "${HTOP_SRC}/linux/LinuxProcessTable.c" || perl -0pi -e \
    's|(   ssize_t r = xReadfileat\(procFd, path, buf, sizeof\(buf\)\);\n)|$1   if (r < 0 \&\& scanMainThread) /* vOS: no task directories */\n      r = xReadfileat(procFd, "stat", buf, sizeof(buf));\n|' \
    "${HTOP_SRC}/linux/LinuxProcessTable.c"
# CPU% is NaN when two scans fall in one clock tick. Its column width is then (uint8_t)NaN, which is
# 255 on RISC-V (0 on x86), and formatting the column aborts htop. Treat NaN as a narrow value.
grep -q 'vOS: NaN' "${HTOP_SRC}/Process.c" || perl -0pi -e \
    's|   if \(percentage < 99\.9F\) \{\n|   if (!(percentage >= 99.9F)) { /* vOS: NaN must not reach the width */\n|' \
    "${HTOP_SRC}/Process.c"
mkdir -p "${HTOP_SRC}/${VOS_TAG}"
(
    cd "${HTOP_SRC}/${VOS_TAG}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --enable-static --disable-unicode \
        --disable-sensors --disable-capabilities --disable-delayacct --disable-affinity --disable-unwind \
        CFLAGS="-O2 ${NCURSES_FLAGS}" LDFLAGS="-L${SYSROOT_USR}/lib" \
        HTOP_NCURSES_CONFIG_SCRIPT=false ac_cv_lib_ncurses_refresh=yes
    # make does not see a rebuilt libncurses.a; link again when it is newer
    find . -maxdepth 1 -name htop ! -newer "${SYSROOT_USR}/lib/libncurses.a" -delete
    make -j "${JOBS}"
    cp htop "${OUT_BIN}/htop"
)

"${STRIP}" "${OUT_BIN}"/*
ls -lh "${OUT_BIN}"
