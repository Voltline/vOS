#!/bin/bash
# FILE: toolchain/build_fish.sh
# Cross-compile fish 4.9.3 for vOS (VOS_ARCH) with the Rust target of toolchain/vos-cargo. fish 4
# is one program: its functions, completions, and themes are inside the binary, fish_indent and
# fish_key_reader are the same program under other names (the disk image links them), and its
# PCRE2 is the copy in the pcre2 crate. The program goes to <out>/fish-bin and the system-wide
# configuration to <out>/fish-root/etc/fish, which the disk image takes as /etc/fish.
#
# Cargo downloads fish's dependencies (crates.io, and git repositories on GitHub and Codeberg)
# into CARGO_HOME on the first build.

set -euo pipefail
unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
OUT_BIN="${VOS_OUT}/fish-bin"
OUT_ROOT="${VOS_OUT}/fish-root"
STRIP="${VOS_STRIP}"

FISH_VER="4.9.3"
FISH_SHA256="20998a25f73217ddcc19f499055fd587e9912d1ad6e7109120fbcf2871f0b98c"

# fetch URL FILE SHA256: download once and check the archive.
fetch() {
    if [ ! -f "$2" ]; then
        echo "==> Downloading $1"
        curl -fL --retry 4 --retry-delay 2 --retry-all-errors "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    vos_sha256_check "$3" "$2"
}

mkdir -p "${THIRD_PARTY}"
FISH_SRC="${THIRD_PARTY}/fish-${FISH_VER}"
FISH_BLD="${THIRD_PARTY}/fish-${FISH_VER}-${VOS_TAG}-build"
fetch "https://github.com/fish-shell/fish-shell/releases/download/${FISH_VER}/fish-${FISH_VER}.tar.xz" \
    "${FISH_SRC}.tar.xz" "${FISH_SHA256}"
[ -d "${FISH_SRC}" ] || tar -xJf "${FISH_SRC}.tar.xz" -C "${THIRD_PARTY}"

# Without the default features: no man pages (they need Sphinx, and vOS has no man) and no
# translations, as fish 3 was built (WITH_GETTEXT=OFF). PREFIX and SYSCONFDIR set the compiled-in
# paths (/etc/fish); without DATADIR fish uses the files inside it instead of /usr/share/fish.
# cargo's git fetches go through the git program, so they use the user's git configuration.
(cd "${FISH_SRC}" && PREFIX=/usr SYSCONFDIR=/etc CARGO_TARGET_DIR="${FISH_BLD}" \
    CARGO_NET_GIT_FETCH_WITH_CLI=true \
    "${ROOT_DIR}/toolchain/vos-cargo" build --release --locked --no-default-features --bin fish)

RUST_TARGET="$("${ROOT_DIR}/toolchain/vos-cargo" print-target)"
mkdir -p "${OUT_BIN}"
cp "${FISH_BLD}/${RUST_TARGET}/release/fish" "${OUT_BIN}/fish.new"
"${STRIP}" --strip-debug "${OUT_BIN}/fish.new"
mv "${OUT_BIN}/fish.new" "${OUT_BIN}/fish"
rm -f "${OUT_BIN}/fish_indent" "${OUT_BIN}/fish_key_reader"

# /etc/fish/config.fish as fish installs it; vOS's own settings are in user/etc/fish/conf.d.
rm -rf "${OUT_ROOT}"
mkdir -p "${OUT_ROOT}/etc/fish/completions" "${OUT_ROOT}/etc/fish/conf.d" "${OUT_ROOT}/etc/fish/functions"
cp "${FISH_SRC}/etc/config.fish" "${OUT_ROOT}/etc/fish/config.fish"

echo "==> Built fish ${FISH_VER}:"
ls -lh "${OUT_BIN}"
