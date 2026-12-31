#!/bin/bash
# FILE: toolchain/build_posix_tools.sh
# Cross-compile the POSIX utilities that vOS takes from other projects into <out>/posix-tools,
# which the disk image takes as /usr: GNU m4, byacc as yacc, flex as lex (with its library as
# libl.a, beside liby.a from user/apps/posix/liby.c), file with its magic database (run by the
# script user/apps/posix/file, for POSIX's options), GNU CSSC for
# the SCCS commands, GNU cflow, and tput and tabs from ncurses (the ncurses that build_bash.sh
# downloads, built once more here with its programs). The sources are downloaded and checked against pinned
# SHA-256s; they are not part of this repository.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"
VOS_CXX="${ROOT_DIR}/toolchain/vos-cxx"
OUT_ROOT="${VOS_OUT}/posix-tools"
JOBS="${JOBS:-8}"
GNU_MIRROR="${GNU_MIRROR:-https://ftp.gnu.org/gnu}"
AR="${VOS_AR}"
RANLIB="${VOS_RANLIB}"
STRIP="${VOS_STRIP}"
HOST="${VOS_TRIPLE}"

M4_VER=1.4.19
M4_SHA256=63aede5c6d33b6d9b13511cd0be2cac046f2e70fd0a07aa9573a04a82783af96
BYACC_VER=20221106
BYACC_SHA256=a899be227bbcac9cf7700f7dbb5a8494688f1f9f0617b510762daeace47b9d12
FLEX_VER=2.6.4
FLEX_SHA256=e87aae032bf07c26f85ac0ed3250998c37621d95f8bd748b31f15b33c45ee995
FILE_VER=5.45
FILE_SHA256=fc97f51029bb0e2c9f4e3bffefdaf678f0e039ee872b9de5c002a6d09c784d82
CSSC_VER=1.4.1
CSSC_SHA256=d1bed0c80246ee4cd49d0aa45307c075d0876fe531057bb1c8b28f5330d651ef
CFLOW_VER=1.7
CFLOW_SHA256=9e278b10ea420a1ab7ecccd8335fc31fb1921e91ab99d77e33df0729e19dca3b

# Flags meant for the host compiler must not reach the cross builds.
unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH

# fetch URL FILE SHA256: download once and check the archive.
fetch() {
    if [ ! -f "$2" ]; then
        echo "==> Downloading $1"
        curl -fL --retry 4 --retry-delay 2 --retry-all-errors "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    vos_sha256_check "$3" "$2"
}

# unpack ARCHIVE DIR: extract next to the archive unless done already.
unpack() {
    [ -d "$2" ] || tar -xf "$1" -C "${THIRD_PARTY}"
}

BUILD_TRIPLE="$(vos_build_triple)"
CROSS=(--host="${HOST}" --build="${BUILD_TRIPLE}" CC="${VOS_CC}" CXX="${VOS_CXX}" AR="${AR}" RANLIB="${RANLIB}")
mkdir -p "${THIRD_PARTY}" "${OUT_ROOT}/bin" "${OUT_ROOT}/lib" "${OUT_ROOT}/share/misc"

# ===== GNU m4 =====
M4_SRC="${THIRD_PARTY}/m4-${M4_VER}"
fetch "${GNU_MIRROR}/m4/m4-${M4_VER}.tar.xz" "${M4_SRC}.tar.xz" "${M4_SHA256}"
unpack "${M4_SRC}.tar.xz" "${M4_SRC}"
mkdir -p "${M4_SRC}/${VOS_TAG}"
(
    cd "${M4_SRC}/${VOS_TAG}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --disable-nls --without-libsigsegv CFLAGS=-O2
    make -j "${JOBS}"
    cp src/m4 "${OUT_ROOT}/bin/m4"
)

# ===== byacc, as yacc =====
BYACC_SRC="${THIRD_PARTY}/byacc-${BYACC_VER}"
fetch "https://invisible-island.net/archives/byacc/byacc-${BYACC_VER}.tgz" "${BYACC_SRC}.tgz" "${BYACC_SHA256}"
unpack "${BYACC_SRC}.tgz" "${BYACC_SRC}"
mkdir -p "${BYACC_SRC}/${VOS_TAG}"
(
    cd "${BYACC_SRC}/${VOS_TAG}"
    [ -f makefile ] || ../configure "${CROSS[@]}" --prefix=/usr CFLAGS=-O2
    make -j "${JOBS}"
    cp yacc "${OUT_ROOT}/bin/yacc"
)

# ===== flex, as lex =====
FLEX_SRC="${THIRD_PARTY}/flex-${FLEX_VER}"
fetch "https://github.com/westes/flex/releases/download/v${FLEX_VER}/flex-${FLEX_VER}.tar.gz" "${FLEX_SRC}.tar.gz" "${FLEX_SHA256}"
unpack "${FLEX_SRC}.tar.gz" "${FLEX_SRC}"
mkdir -p "${FLEX_SRC}/${VOS_TAG}"
(
    cd "${FLEX_SRC}/${VOS_TAG}"
    # The scanner of flex itself comes pre-generated in the release, so no flex is needed to build
    # it; at run time flex calls m4 from /usr/bin.
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --disable-nls --disable-bootstrap \
        --disable-shared --enable-static ac_cv_path_M4=/usr/bin/m4 \
        ac_cv_func_malloc_0_nonnull=yes ac_cv_func_realloc_0_nonnull=yes CFLAGS=-O2
    make -j "${JOBS}" -C src flex libfl.la
    cp src/flex "${OUT_ROOT}/bin/flex"
    cp src/.libs/libfl.a "${OUT_ROOT}/lib/libfl.a"
    cp src/.libs/libfl.a "${OUT_ROOT}/lib/libl.a"
)

# ===== liby.a: yacc's main() and yyerror() =====
LIBY_OBJ="${OUT_ROOT}/lib/liby.o"
"${VOS_CC}" -std=gnu11 -O2 -Wall -Wextra -Werror -c "${ROOT_DIR}/user/apps/posix/liby.c" -o "${LIBY_OBJ}"
rm -f "${OUT_ROOT}/lib/liby.a"
"${AR}" rcs "${OUT_ROOT}/lib/liby.a" "${LIBY_OBJ}"
rm -f "${LIBY_OBJ}"

# ===== file and its magic database =====
FILE_SRC="${THIRD_PARTY}/file-${FILE_VER}"
fetch "https://astron.com/pub/file/file-${FILE_VER}.tar.gz" "${FILE_SRC}.tar.gz" "${FILE_SHA256}"
unpack "${FILE_SRC}.tar.gz" "${FILE_SRC}"
# The magic database is compiled by a file of the same version, so one is built for this machine
# first.
FILE_HOST="${FILE_SRC}/host-build"
if [ ! -x "${FILE_HOST}/src/file" ]; then
    mkdir -p "${FILE_HOST}"
    (
        cd "${FILE_HOST}"
        env CC="$(vos_cc_for_build)" ../configure --disable-shared --enable-static --disable-libseccomp --disable-zlib \
            --disable-bzlib --disable-xzlib --disable-zstdlib --disable-lzlib
        make -j "${JOBS}" -C src magic.h file
    )
fi
mkdir -p "${FILE_SRC}/${VOS_TAG}"
(
    cd "${FILE_SRC}/${VOS_TAG}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --datadir=/usr/share --disable-shared \
        --enable-static --disable-libseccomp --disable-zlib --disable-bzlib --disable-xzlib --disable-zstdlib \
        --disable-lzlib CFLAGS=-O2
    make -j "${JOBS}" -C src magic.h file
    make -C magic magic.mgc FILE_COMPILE="${FILE_HOST}/src/file"
    # /usr/bin/file is user/apps/posix/file, which takes POSIX's options and runs this one
    mkdir -p "${OUT_ROOT}/libexec/file"
    rm -f "${OUT_ROOT}/bin/file"
    cp src/file "${OUT_ROOT}/libexec/file/file"
    cp magic/magic.mgc "${OUT_ROOT}/share/misc/magic.mgc"
)

# ===== tput and tabs from ncurses =====
NCURSES_VER=6.5
NCURSES_SRC="${THIRD_PARTY}/ncurses-${NCURSES_VER}"
NCURSES_BLD="${THIRD_PARTY}/ncurses-${VOS_TAG}-progs"
if [ ! -d "${NCURSES_SRC}" ]; then
    tar -xzf "${THIRD_PARTY}/ncurses-${NCURSES_VER}.tar.gz" -C "${THIRD_PARTY}"
fi
mkdir -p "${NCURSES_BLD}"
(
    cd "${NCURSES_BLD}"
    # the same settings as the library in build_bash.sh, so that the programs find the same
    # terminal descriptions
    [ -f Makefile ] || "${NCURSES_SRC}/configure" --host="${HOST}" --prefix=/usr --with-normal --without-shared \
        --without-debug --without-cxx --without-cxx-binding --without-ada --without-manpages --without-tests \
        --with-abi-version=5 --enable-termcap --with-default-terminfo-dir=/usr/share/terminfo \
        --with-terminfo-dirs=/usr/share/terminfo:/etc/terminfo \
        --with-fallbacks=vt100,xterm,xterm-256color,linux,dumb,screen,screen-256color,tmux,tmux-256color \
        --disable-stripping CC="${VOS_CC}" AR="${AR}" RANLIB="${RANLIB}" CFLAGS="-O2"
    make -j "${JOBS}" libs
    make -j "${JOBS}" -C progs tput tabs
    cp progs/tput progs/tabs "${OUT_ROOT}/bin/"
)

# ===== GNU CSSC: the SCCS commands =====
CSSC_SRC="${THIRD_PARTY}/CSSC-${CSSC_VER}"
fetch "${GNU_MIRROR}/cssc/CSSC-${CSSC_VER}.tar.gz" "${CSSC_SRC}.tar.gz" "${CSSC_SHA256}"
unpack "${CSSC_SRC}.tar.gz" "${CSSC_SRC}"
mkdir -p "${CSSC_SRC}/${VOS_TAG}"
(
    cd "${CSSC_SRC}/${VOS_TAG}"
    # gnulib cannot run its test of gettimeofday() when cross-compiling; musl's leaves localtime()'s
    # buffer alone
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --libexecdir=/usr/libexec \
        --disable-binary gl_cv_func_gettimeofday_clobber=no CFLAGS=-O2 CXXFLAGS=-O2
    make -j "${JOBS}" -C gl
    make -j "${JOBS}" -C auxfiles
    make -j "${JOBS}" -C src
    for p in admin delta get prs rmdel sact sccs unget val cdc prt; do
        cp "src/${p}" "${OUT_ROOT}/bin/${p}"
    done
)
CSSC_SCRIPT="${CSSC_SRC}/${VOS_TAG}/src/sccsdiff"

# ===== GNU cflow =====
CFLOW_SRC="${THIRD_PARTY}/cflow-${CFLOW_VER}"
fetch "${GNU_MIRROR}/cflow/cflow-${CFLOW_VER}.tar.xz" "${CFLOW_SRC}.tar.xz" "${CFLOW_SHA256}"
unpack "${CFLOW_SRC}.tar.xz" "${CFLOW_SRC}"
mkdir -p "${CFLOW_SRC}/${VOS_TAG}"
(
    cd "${CFLOW_SRC}/${VOS_TAG}"
    [ -f Makefile ] || ../configure "${CROSS[@]}" --prefix=/usr --disable-nls CFLAGS=-O2
    make -j "${JOBS}" -C gnu
    make -j "${JOBS}" -C src
    cp src/cflow "${OUT_ROOT}/bin/cflow"
)

# sccsdiff is a shell script; the rest are stripped
cp "${CSSC_SCRIPT}" "${OUT_ROOT}/bin/sccsdiff"
for f in "${OUT_ROOT}"/bin/* "${OUT_ROOT}/libexec/file/file"; do
    if [ "$(head -c 4 "$f" | tail -c 3)" = "ELF" ]; then "${STRIP}" "$f"; fi
done
ls -lh "${OUT_ROOT}/bin" "${OUT_ROOT}/lib" "${OUT_ROOT}/share/misc"
