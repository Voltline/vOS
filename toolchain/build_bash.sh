#!/bin/bash
# FILE: toolchain/build_bash.sh
# Cross-compile full ncurses (termcap/terminfo with built-in fallbacks) and
# full GNU Bash 5.2.37 (with readline, history, job control, arrays) for vOS (VOS_ARCH).

set -euo pipefail

# Flags meant for the host compiler or the kernel (the Makefile exports its own) must not reach
# the cross builds.
unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS MAKEFLAGS MFLAGS

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"
OUT_ELF="${1:-${VOS_OUT}/user_bash.elf}"
GNU_MIRROR="${GNU_MIRROR:-https://ftp.gnu.org/gnu}"
JOBS="${JOBS:-8}"

if [ -x /opt/homebrew/opt/llvm/bin/llvm-ar ]; then
    AR="/opt/homebrew/opt/llvm/bin/llvm-ar"
    RANLIB="/opt/homebrew/opt/llvm/bin/llvm-ranlib"
    STRIP="/opt/homebrew/opt/llvm/bin/llvm-strip"
else
    AR="$(command -v llvm-ar || command -v ar)"
    RANLIB="$(command -v llvm-ranlib || command -v ranlib)"
    STRIP="$(command -v llvm-strip || command -v strip)"
fi

mkdir -p "${THIRD_PARTY}" "$(dirname "${OUT_ELF}")"

# ===== 1. Cross-compile ncurses 6.5 (static libncurses.a with built-in entries for the terminal types vOS uses) =====
NCURSES_VER="6.5"
NCURSES_TAR="${THIRD_PARTY}/ncurses-${NCURSES_VER}.tar.gz"
NCURSES_SRC="${THIRD_PARTY}/ncurses-${NCURSES_VER}"
NCURSES_BLD="${THIRD_PARTY}/ncurses-${VOS_TAG}-build"

# The stamp marks a build with the pairs fix and /usr/share/terminfo search path
NCURSES_STAMP="${SYSROOT_USR}/lib/.ncurses-terminfo-v2"
if [ ! -f "${SYSROOT_USR}/lib/libncurses.a" ] || [ ! -f "${NCURSES_STAMP}" ]; then
    if [ ! -f "${NCURSES_TAR}" ]; then
        echo "==> Downloading ncurses ${NCURSES_VER}"
        curl -fL "${GNU_MIRROR}/ncurses/ncurses-${NCURSES_VER}.tar.gz" -o "${NCURSES_TAR}"
    fi
    if [ ! -d "${NCURSES_SRC}" ]; then
        tar -xzf "${NCURSES_TAR}" -C "${THIRD_PARTY}"
    fi
    rm -rf "${NCURSES_BLD}"
    mkdir -p "${NCURSES_BLD}"
    echo "==> Configuring & building static ${VOS_ARCH} ncurses ${NCURSES_VER}"
    (
        cd "${NCURSES_BLD}"
        "${NCURSES_SRC}/configure" \
            --host="${VOS_TRIPLE}" \
            --prefix="${SYSROOT_USR}" \
            --with-normal \
            --without-shared \
            --without-debug \
            --without-cxx \
            --without-cxx-binding \
            --without-ada \
            --without-manpages \
            --without-progs \
            --without-tests \
            --without-dbmalloc \
            --without-dmalloc \
            --with-abi-version=5 \
            --enable-termcap \
            --with-default-terminfo-dir=/usr/share/terminfo \
            --with-terminfo-dirs=/usr/share/terminfo:/etc/terminfo \
            --with-fallbacks=vt100,xterm,xterm-256color,linux,dumb,screen,screen-256color,tmux,tmux-256color \
            --disable-stripping \
            CC="${VOS_CC}" \
            AR="${AR}" \
            RANLIB="${RANLIB}" \
            CFLAGS="-O2"
        # Without extended colours ncurses keeps numbers in shorts, but the generated fallback
        # entries for the 256-colour terminals say pairs#65536, which wraps to 0: has_colors()
        # still answers yes, yet no colour pair can be set, so htop draws without colour.
        # Clamp to the largest short, as tic does for such entries.
        make -C ncurses ./fallback.c
        sed -i.orig -E 's#(/\* +[0-9]+: pairs +\*/[[:space:]]+)65536,#\132767,#' ncurses/fallback.c
        if grep -q 'pairs.*65536' ncurses/fallback.c; then echo "ncurses: pairs fix did not apply" >&2; exit 1; fi
        make -j"${JOBS}" libs
        make -j1 install.libs install.includes # Both install the same headers
    )
    touch "${NCURSES_STAMP}"
fi

# ===== 2. Cross-compile full GNU Bash 5.2.37 =====
BASH_VER="5.2.37"
BASH_TAR="${THIRD_PARTY}/bash-${BASH_VER}.tar.gz"
BASH_SRC="${THIRD_PARTY}/bash-${BASH_VER}"
BASH_BLD="${THIRD_PARTY}/bash-${VOS_TAG}-build"

if [ ! -f "${BASH_TAR}" ]; then
    echo "==> Downloading GNU Bash ${BASH_VER}"
    curl -fL "${GNU_MIRROR}/bash/bash-${BASH_VER}.tar.gz" -o "${BASH_TAR}"
fi
if [ ! -d "${BASH_SRC}" ]; then
    tar -xzf "${BASH_TAR}" -C "${THIRD_PARTY}"
fi

rm -rf "${BASH_BLD}"
mkdir -p "${BASH_BLD}"

echo "==> Configuring & building full static ${VOS_ARCH} GNU Bash ${BASH_VER}"
(
    cd "${BASH_BLD}"
    "${BASH_SRC}/configure" \
        --host="${VOS_TRIPLE}" \
        --prefix=/usr \
        --without-bash-malloc \
        --enable-readline \
        --enable-history \
        --enable-bang-history \
        --enable-job-control \
        --enable-progcomp \
        --enable-alias \
        --enable-arith-for-command \
        --enable-array-variables \
        --enable-brace-expansion \
        --enable-cond-command \
        --enable-cond-regexp \
        --enable-directory-stack \
        --enable-extended-glob \
        --enable-process-substitution \
        --with-curses \
        --disable-nls \
        CC="${VOS_CC}" \
        CC_FOR_BUILD="cc -isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk" \
        AR="${AR}" \
        RANLIB="${RANLIB}" \
        CFLAGS="-O2 -Wno-deprecated-non-prototype -Wno-parentheses -I${SYSROOT_USR}/include/ncurses -I${SYSROOT_USR}/include" \
        LDFLAGS="-L${SYSROOT_USR}/lib" \
        bash_cv_getcwd_malloc=yes \
        bash_cv_job_control_missing=present \
        bash_cv_sys_named_pipes=present \
        bash_cv_func_sigsetjmp=present \
        bash_cv_func_ctype_nonascii=yes \
        bash_cv_unusable_rtsigs=no \
        bash_cv_wcwidth_broken=no \
        bash_cv_termcap_lib=libncurses \
        ac_cv_func_strcoll_works=yes \
        ac_cv_func_mmap_fixed_mapped=yes
    make -j"${JOBS}" bash
)

cp "${BASH_BLD}/bash" "${OUT_ELF}"
if [ -x "${STRIP}" ]; then
    "${STRIP}" --strip-debug "${OUT_ELF}"
fi

echo "==> Built full GNU Bash ${BASH_VER} for ${VOS_ARCH}:"
ls -lh "${OUT_ELF}"
