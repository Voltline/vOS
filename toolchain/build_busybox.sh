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
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
OUT_ELF="${1:-${VOS_OUT}/user_busybox.elf}"
JOBS="${JOBS:-8}"

VER="1.37.0"
SHA256="3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4"
TAR="${THIRD_PARTY}/busybox-${VER}.tar.bz2"
SRC="${THIRD_PARTY}/busybox-${VER}"
# BusyBox builds in its source tree, so each architecture gets its own copy.
UNPACK="${THIRD_PARTY}"
if [ "${VOS_ARCH}" != riscv64 ]; then
    UNPACK="${THIRD_PARTY}/busybox-${VOS_TAG}"
    SRC="${UNPACK}/busybox-${VER}"
fi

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
    mkdir -p "${UNPACK}"
    tar -xjf "${TAR}" -C "${UNPACK}"
fi

cd "${SRC}"
MAKE_ARGS=(
    ARCH="${VOS_LINUX_ARCH}"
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

# musl ships no kernel headers. udhcpc needs the classic BPF and packet-socket definitions.
LINUX_INC="${VOS_SYSROOT}/usr/include/linux"
mkdir -p "${LINUX_INC}"
cat > "${LINUX_INC}/filter.h" <<'EOF'
#ifndef _LINUX_FILTER_H
#define _LINUX_FILTER_H
#include <stdint.h>
struct sock_filter {
    uint16_t code;
    uint8_t jt;
    uint8_t jf;
    uint32_t k;
};
struct sock_fprog {
    unsigned short len;
    struct sock_filter *filter;
};
#define BPF_LD   0x00
#define BPF_LDX  0x01
#define BPF_ST   0x02
#define BPF_STX  0x03
#define BPF_ALU  0x04
#define BPF_JMP  0x05
#define BPF_RET  0x06
#define BPF_MISC 0x07
#define BPF_W    0x00
#define BPF_H    0x08
#define BPF_B    0x10
#define BPF_IMM  0x00
#define BPF_ABS  0x20
#define BPF_IND  0x40
#define BPF_MEM  0x60
#define BPF_LEN  0x80
#define BPF_MSH  0xa0
#define BPF_JA   0x00
#define BPF_JEQ  0x10
#define BPF_JGT  0x20
#define BPF_JGE  0x30
#define BPF_JSET 0x40
#define BPF_K    0x00
#define BPF_X    0x08
#define BPF_STMT(code, k) { (unsigned short)(code), 0, 0, k }
#define BPF_JUMP(code, k, jt, jf) { (unsigned short)(code), jt, jf, k }
#endif
EOF
cat > "${LINUX_INC}/if_packet.h" <<'EOF'
#ifndef _LINUX_IF_PACKET_H
#define _LINUX_IF_PACKET_H
#include <stdint.h>
#include <netpacket/packet.h>
struct tpacket_auxdata {
    uint32_t tp_status;
    uint32_t tp_len;
    uint32_t tp_snaplen;
    uint16_t tp_mac;
    uint16_t tp_net;
    uint16_t tp_vlan_tci;
    uint16_t tp_vlan_tpid;
};
#define TP_STATUS_CSUMNOTREADY 0x8
#endif
EOF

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
