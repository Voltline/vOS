#!/bin/bash
# FILE: toolchain/build_vim.sh
# Cross-compile Vim for vOS (VOS_ARCH) against the static ncurses that build_bash.sh installs. The binary
# goes to <out>/vim-bin/vim and the runtime files to <out>/vim-root, which the disk image takes as
# /usr/share/vim: vim91 holds the runtime, with vLang's plugin from $VLANG_DIR/editors/vim added,
# and vimrc is the system-wide configuration.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"
OUT_BIN="${VOS_OUT}/vim-bin"
OUT_ROOT="${VOS_OUT}/vim-root"
VLANG_DIR="${VLANG_DIR:-${ROOT_DIR}/../vLang}"
JOBS="${JOBS:-8}"
STRIP="$(command -v /opt/homebrew/opt/llvm/bin/llvm-strip || command -v llvm-strip || command -v strip)"

VIM_VER="9.1.2148"
VIM_SHA256="f9ec31df8f1a78e130dd06c395e6626c2a8a8ec2705d8e7b7667bd3ecd499c6b"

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
VIM_SRC="${THIRD_PARTY}/vim-${VIM_VER}"
fetch "https://github.com/vim/vim/archive/refs/tags/v${VIM_VER}.tar.gz" "${THIRD_PARTY}/vim-${VIM_VER}.tar.gz" "${VIM_SHA256}"
VIM_TAR="${VIM_SRC}.tar.gz"
# Vim builds in its source tree, so each architecture gets its own copy.
UNPACK="${THIRD_PARTY}"
if [ "${VOS_ARCH}" != riscv64 ]; then
    UNPACK="${THIRD_PARTY}/vim-${VOS_TAG}"
    VIM_SRC="${UNPACK}/vim-${VIM_VER}"
fi
[ -d "${VIM_SRC}" ] || { mkdir -p "${UNPACK}"; tar -xzf "${VIM_TAR}" -C "${UNPACK}"; }

# Vim builds in its source tree. The vim_cv_* results are checks that would run a program.
cd "${VIM_SRC}/src"
# Flags meant for the host compiler must not reach the cross build.
unset CPPFLAGS LDFLAGS CFLAGS
if [ ! -f auto/config.status ] || [ "${VIM_RECONFIGURE:-0}" = 1 ]; then
    ./configure \
        --host="${VOS_TRIPLE}" \
        --build="$(uname -m)-apple-darwin" \
        --prefix=/usr \
        --with-features=huge \
        --with-tlib=ncurses \
        --enable-multibyte \
        --enable-terminal \
        --with-compiledby=vOS \
        --disable-darwin \
        --disable-gui \
        --without-x \
        --disable-nls \
        --disable-netbeans \
        --disable-channel \
        --disable-sound \
        --disable-libsodium \
        --disable-canberra \
        --disable-xattr \
        --disable-gpm \
        --disable-sysmouse \
        --disable-selinux \
        --disable-smack \
        CC="${VOS_CC}" \
        CFLAGS="-O2 -I${SYSROOT_USR}/include/ncurses -I${SYSROOT_USR}/include" \
        LDFLAGS="-L${SYSROOT_USR}/lib" \
        vim_cv_uname_output=Linux \
        vim_cv_uname_r_output=6.0 \
        vim_cv_uname_m_output="${VOS_ARCH}" \
        vim_cv_toupper_broken=no \
        vim_cv_terminfo=yes \
        vim_cv_tgetent=zero \
        vim_cv_getcwd_broken=no \
        vim_cv_stat_ignores_slash=no \
        vim_cv_memmove_handles_overlap=yes \
        vim_cv_bcopy_handles_overlap=yes \
        vim_cv_memcpy_handles_overlap=no \
        vim_cv_tty_group=world \
        vim_cv_tty_mode=0620 \
        ac_cv_sizeof_int=4 \
        ac_cv_sizeof_long=8 \
        ac_cv_sizeof_time_t=8 \
        ac_cv_sizeof_off_t=8 \
        ac_cv_small_wchar_t=no
fi
# osdef.sh preprocesses without the include paths and would declare libc and termcap functions
# with old prototypes; musl and ncurses declare them all.
echo '/* Empty: the system headers declare everything (vOS build) */' > auto/osdef.h
make -j "${JOBS}"

mkdir -p "${OUT_BIN}"
cp vim "${OUT_BIN}/vim"
cp xxd/xxd "${OUT_BIN}/xxd"
"${STRIP}" "${OUT_BIN}/vim" "${OUT_BIN}/xxd"

# Runtime files without the parts that are large and rarely needed on vOS
rm -rf "${OUT_ROOT}"
mkdir -p "${OUT_ROOT}"
cp -R "${VIM_SRC}/runtime" "${OUT_ROOT}/vim91"
cd "${OUT_ROOT}/vim91"
rm -rf spell lang print icons pixmaps tools tutor macmap.vim ./*.desktop ./*.png ./*.svg ./*.ico ./*.xpm ./*.pdf ./*.bmp
rm -f doc/*.1 doc/*-??.txt doc/Make* doc/*.pl doc/*.awk doc/*.css doc/*.vim
rm -rf syntax/generator
find . -name testdir -type d -prune -exec rm -rf {} +
find . \( -name 'Make*' -o -name '*.awk' -o -name '*.bat' -o -name '*.info' \) -type f -exec rm -f {} +
cp -R "${VLANG_DIR}/editors/vim/." "${OUT_ROOT}/vim91/"
cp "${ROOT_DIR}/user/vim/vimrc" "${OUT_ROOT}/vimrc"
echo "==> Vim ${VIM_VER}: $(du -sh "${OUT_ROOT}/vim91" | cut -f1) of runtime files"
