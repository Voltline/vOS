#!/bin/bash
# FILE: toolchain/build_terminfo.sh
# Compile a curated set of ABI-5 terminfo entries from ncurses 6.5's terminfo.src
# into build/terminfo (architecture-independent binary database for /usr/share/terminfo).

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
NCURSES_VER="6.5"
NCURSES_TAR="${ROOT_DIR}/build/third_party/ncurses-${NCURSES_VER}.tar.gz"
NCURSES_SRC="${ROOT_DIR}/build/third_party/ncurses-${NCURSES_VER}"
OUT_DIR="${ROOT_DIR}/build/terminfo"
GNU_MIRROR="${GNU_MIRROR:-https://ftp.gnu.org/gnu}"

TIC_BIN="$(command -v tic || true)"
if [ -z "${TIC_BIN}" ]; then
    echo "Error: host 'tic' not found (required to compile terminfo database)" >&2
    exit 1
fi

if [ ! -f "${NCURSES_SRC}/misc/terminfo.src" ]; then
    mkdir -p "${ROOT_DIR}/build/third_party"
    if [ ! -f "${NCURSES_TAR}" ]; then
        echo "==> Downloading ncurses ${NCURSES_VER}"
        curl -fL --retry 4 --retry-delay 2 --retry-all-errors "${GNU_MIRROR}/ncurses/ncurses-${NCURSES_VER}.tar.gz" -o "${NCURSES_TAR}"
    fi
    tar -xzf "${NCURSES_TAR}" -C "${ROOT_DIR}/build/third_party"
fi

# Compile the full terminfo.src into a temporary staging dir, then keep a curated set of
# common terminal types (plus any aliases they reference) so the disk image stays small.
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

echo "==> Compiling terminfo database with ${TIC_BIN}"
"${TIC_BIN}" -o "${TMP_DIR}" "${NCURSES_SRC}/misc/terminfo.src" 2>/dev/null || true

TERMS=(
    ansi
    dumb
    linux
    vt100 vt102 vt220
    xterm xterm-color xterm-256color xterm-direct
    screen screen-256color
    tmux tmux-256color
    rxvt rxvt-256color rxvt-unicode rxvt-unicode-256color
    alacritty alacritty-direct
    foot foot-direct
    xterm-kitty
    putty putty-256color
    konsole-256color gnome-256color vte-256color
    eterm-color
)

rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}"
copied=0
for t in "${TERMS[@]}"; do
    first="${t:0:1}"
    src="${TMP_DIR}/${first}/${t}"
    # macOS tic may store hex-encoded first-char dirs (e.g. 78/xterm)
    if [ ! -f "${src}" ]; then
        hex="$(printf '%x' "'${first}")"
        src="${TMP_DIR}/${hex}/${t}"
    fi
    if [ -f "${src}" ]; then
        mkdir -p "${OUT_DIR}/${first}"
        cp "${src}" "${OUT_DIR}/${first}/${t}"
        copied=$((copied + 1))
    fi
done

if [ ! -f "${OUT_DIR}/x/xterm-256color" ] || [ ! -f "${OUT_DIR}/a/alacritty" ]; then
    echo "Error: expected terminfo entries missing in ${OUT_DIR}" >&2
    exit 1
fi

echo "==> Terminfo database ready: ${copied} entries in ${OUT_DIR}"
du -sh "${OUT_DIR}"
