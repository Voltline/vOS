#!/bin/bash
# FILE: toolchain/build_busybox.sh
# Cross-compile BusyBox for vOS with the applets listed in busybox.config.
#
# Usage: build_busybox.sh [output.elf]
# Also writes <output>.links, the list of applet names to install as symbolic links.

set -euo pipefail
# Do not let the flags of a calling make leak into this build.
unset CFLAGS CPPFLAGS LDFLAGS MAKEFLAGS MFLAGS MAKELEVEL

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
OUT_ELF="${1:-${ROOT_DIR}/build/user_busybox.elf}"
JOBS="${JOBS:-8}"

VER="1.37.0"
SHA256="3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4"
TAR="${THIRD_PARTY}/busybox-${VER}.tar.bz2"
SRC="${THIRD_PARTY}/busybox-${VER}"

if [ -x /opt/homebrew/opt/llvm/bin/llvm-ar ]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin/"
else
    LLVM_BIN=""
fi

mkdir -p "${THIRD_PARTY}" "$(dirname "${OUT_ELF}")"
OUT_ELF="$(cd "$(dirname "${OUT_ELF}")" && pwd)/$(basename "${OUT_ELF}")"
if [ ! -f "${TAR}" ]; then
    echo "==> Downloading BusyBox ${VER}"
    curl -fL "https://busybox.net/downloads/busybox-${VER}.tar.bz2" -o "${TAR}"
fi
if ! echo "${SHA256}  ${TAR}" | shasum -a 256 -c - >/dev/null; then
    echo "Error: checksum mismatch for ${TAR}" >&2
    exit 1
fi
if [ ! -d "${SRC}" ]; then
    tar -xjf "${TAR}" -C "${THIRD_PARTY}"
fi

cd "${SRC}"
MAKE_ARGS=(
    ARCH=riscv
    HOSTCC=cc
    HOSTCFLAGS="-w -O1"
    CC="${ROOT_DIR}/toolchain/vos-cc"
    AR="${LLVM_BIN}llvm-ar"
    NM="${LLVM_BIN}llvm-nm"
    STRIP="${LLVM_BIN}llvm-strip"
    OBJCOPY="${LLVM_BIN}llvm-objcopy"
    SKIP_STRIP=y
    # BB_GLOBAL_CONST: BusyBox writes to pointers it declares const, which Clang miscompiles.
    EXTRA_CFLAGS="-DBB_GLOBAL_CONST= -Wno-ignored-optimization-argument -Wno-string-plus-int -Wno-unused-command-line-argument"
)

echo "==> Configuring BusyBox ${VER}"
make "${MAKE_ARGS[@]}" allnoconfig >/dev/null
# Replace each option that appears in busybox.config, then let kconfig fill in the rest.
awk -F= '
    NR == FNR { if ($0 !~ /^#/ && NF >= 2) want["CONFIG_" $1] = substr($0, index($0, "=") + 1); next }
    {
        name = $1
        if ($0 ~ /^# CONFIG_.* is not set$/) name = $2 == "" ? $0 : $1
        sub(/^# /, "", name); sub(/ is not set$/, "", name)
        if (name in want) { print name "=" want[name]; next }
        print
    }
' "${ROOT_DIR}/toolchain/busybox.config" .config > .config.new
mv .config.new .config
yes "" 2>/dev/null | make "${MAKE_ARGS[@]}" oldconfig >/dev/null || true

echo "==> Building BusyBox ${VER}"
make "${MAKE_ARGS[@]}" -j"${JOBS}" busybox busybox.links

"${LLVM_BIN}llvm-strip" busybox_unstripped -o "${OUT_ELF}"
sed 's,.*/,,' busybox.links | sort -u > "${OUT_ELF%.elf}.links"
echo "==> Built BusyBox ${VER}: $(wc -l < "${OUT_ELF%.elf}.links" | tr -d ' ') applets"
ls -lh "${OUT_ELF}"
