#!/bin/bash
# FILE: toolchain/check_prereqs.sh
# `make doctor`: checks the programs the build runs on the host and prints one line for each that
# is missing, with how to get it, then whether the networks the first build downloads from answer.
# VOS_ARCH picks the QEMU to look for. Exits 1 if a program is missing.

set -uo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"

MAC=0
[ "$(uname -s)" = Darwin ] && MAC=1
missing=0

# need NAME PATH-OR-EMPTY HOW: one line for a missing program
need() {
    if [ -n "$2" ] && [ -x "$2" ]; then
        printf '  ok       %-22s %s\n' "$1" "$2"
    else
        printf '  MISSING  %-22s %s\n' "$1" "$3"
        missing=1
    fi
}
pick() { # HOW-on-macOS HOW-elsewhere
    if [ "${MAC}" = 1 ]; then echo "$1"; else echo "$2"; fi
}

echo "Programs (VOS_ARCH=${VOS_ARCH}):"
need clang "${VOS_LLVM_BIN:+${VOS_LLVM_BIN}/clang}" "$(pick 'brew install llvm (LLVM_BIN= picks another)' 'install clang and llvm (LLVM_BIN= picks another)')"
need clang++ "${VOS_LLVM_BIN:+${VOS_LLVM_BIN}/clang++}" "$(pick 'brew install llvm' 'install clang')"
need ld.lld "${VOS_LLD}" "$(pick 'brew install lld (LLD_BIN= picks another)' 'install lld (LLD_BIN= picks another)')"
need llvm-ar "${VOS_AR}" "$(pick 'brew install llvm' 'install llvm')"
need llvm-objcopy "${VOS_OBJCOPY}" "$(pick 'brew install llvm' 'install llvm')"
need cmake "$(command -v cmake || echo /opt/homebrew/bin/cmake)" "$(pick 'brew install cmake' 'install cmake')"
need ninja "$(command -v ninja || echo /opt/homebrew/bin/ninja)" "$(pick 'brew install ninja' 'install ninja-build')"
need python3 "$(command -v python3 || true)" "$(pick 'brew install python' 'install python3')"
need git "$(command -v git || true)" "$(pick 'xcode-select --install' 'install git')"
need curl "$(command -v curl || true)" "install curl"
need qemu-system-"${VOS_ARCH}" "$(command -v "qemu-system-${VOS_ARCH}" || true)" "$(pick 'brew install qemu' "install qemu-system for ${VOS_ARCH}")"
rustup_path="$(command -v rustup || true)"
if [ -z "${rustup_path}" ]; then
    for candidate in "$(brew --prefix rustup 2> /dev/null || true)/bin/rustup" \
        /opt/homebrew/opt/rustup/bin/rustup /usr/local/opt/rustup/bin/rustup "${HOME}/.cargo/bin/rustup"; do
        if [ -x "${candidate}" ]; then rustup_path="${candidate}"; break; fi
    done
fi
need rustup "${rustup_path}" "$(pick 'brew install rustup (it need not be on PATH)' 'see https://rustup.rs')"
if [ ! -f "${ROOT_DIR}/../vLang/Makefile" ]; then
    printf '  MISSING  %-22s %s\n' "../vLang" "git clone https://github.com/Voltline/vLang next to vOS"
    missing=1
else
    printf '  ok       %-22s %s\n' "../vLang" "$(cd "${ROOT_DIR}/../vLang" && pwd)"
fi

# The first build downloads sources and Rust crates. A host that does not answer is a line, not a
# failure: the downloads may already be there, and mirrors stand in for some.
echo "Networks the first build downloads from:"
reach() { # NAME URL HINT
    if curl -fsS -o /dev/null --max-time 8 "$2" 2> /dev/null; then
        printf '  ok       %s\n' "$1"
    else
        printf '  no answer from %s: %s\n' "$1" "$3"
    fi
}
TIMEOUT=()
command -v timeout > /dev/null && TIMEOUT=(timeout 15)  # macOS has no timeout
if GIT_TERMINAL_PROMPT=0 ${TIMEOUT[@]+"${TIMEOUT[@]}"} git ls-remote https://github.com/Voltline/vLang HEAD > /dev/null 2>&1; then
    printf '  ok       %s\n' github.com
else
    printf '  no answer from %s: %s\n' github.com "source archives and git dependencies come from it"
fi
reach static.rust-lang.org https://static.rust-lang.org/dist/channel-rust-stable.toml.sha256 \
    "rustup installs Rust from it; RUSTUP_DIST_SERVER can name a mirror"
reach index.crates.io https://index.crates.io/config.json \
    "cargo downloads crates from it; VOS_CRATES_MIRROR can name a mirror (docs/rust.md)"

if [ "${missing}" = 0 ]; then
    echo "All programs found."
fi
exit "${missing}"
