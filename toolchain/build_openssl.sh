#!/bin/bash
# FILE: toolchain/build_openssl.sh
# Cross-compile OpenSSL 3.4.0 (static libssl.a + libcrypto.a, -fPIC) into the vOS sysroot.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"

VER=3.4.0
SHA256=e15dda82fe2fe8139dc2ac21a36d4ca01d5313c75f99f46c4e8a27709b7294bf
SRC="${THIRD_PARTY}/openssl-${VER}"
TAR="${SRC}.tar.gz"
BUILD="${THIRD_PARTY}/openssl-${VOS_TAG}-build"

case "${VOS_ARCH}" in
    riscv64) OSSL_TARGET=linux64-riscv64 ;;
    aarch64) OSSL_TARGET=linux-aarch64 ;;
esac

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "https://github.com/openssl/openssl/releases/download/openssl-${VER}/openssl-${VER}.tar.gz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xzf "${TAR}" -C "${THIRD_PARTY}"

mkdir -p "${BUILD}"
LINUX_HDR_FLAG=""
if [ -d "${VOS_OUT}/linux-headers/include" ]; then
    LINUX_HDR_FLAG="-idirafter ${VOS_OUT}/linux-headers/include"
fi
(
    cd "${BUILD}"
    if [ ! -f Makefile ]; then
        perl "${SRC}/Configure" "${OSSL_TARGET}" \
            no-shared no-tests no-docs no-apps no-async no-engine no-dso no-asm \
            --prefix=/usr \
            --libdir=lib \
            --openssldir=/etc/ssl \
            CC="${ROOT_DIR}/toolchain/vos-cc" \
            AR="${VOS_AR}" \
            RANLIB="${VOS_RANLIB}" \
            CFLAGS="-O2 -fPIC ${LINUX_HDR_FLAG}" \
            > "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
    else
        # Re-run Configure if CFLAGS didn't have linux-headers yet.
        if [ -n "${LINUX_HDR_FLAG}" ] && ! grep -q "linux-headers" Makefile; then
            rm -f Makefile
            perl "${SRC}/Configure" "${OSSL_TARGET}" \
                no-shared no-tests no-docs no-apps no-async no-engine no-dso no-asm \
                --prefix=/usr \
                --libdir=lib \
                --openssldir=/etc/ssl \
                CC="${ROOT_DIR}/toolchain/vos-cc" \
                AR="${VOS_AR}" \
                RANLIB="${VOS_RANLIB}" \
                CFLAGS="-O2 -fPIC ${LINUX_HDR_FLAG}" \
                > "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
        fi
    fi
    make -j"${JOBS}" build_libs >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
    make DESTDIR="${VOS_SYSROOT}" install_dev >> "${BUILD}.log" 2>&1 || { tail -50 "${BUILD}.log"; exit 1; }
)

# Normalize pkg-config prefix to the host sysroot path so cross-pkg-config finds them.
for pc in openssl.pc libssl.pc libcrypto.pc; do
    p="${SYSROOT_USR}/lib/pkgconfig/${pc}"
    if [ -f "${p}" ]; then
        sed -i.bak "s|^prefix=/usr$|prefix=${SYSROOT_USR}|" "${p}"
        rm -f "${p}.bak"
    fi
done

test -f "${SYSROOT_USR}/lib/libssl.a"
test -f "${SYSROOT_USR}/lib/libcrypto.a"
test -f "${SYSROOT_USR}/include/openssl/ssl.h"
echo "==> OpenSSL ${VER} installed in ${SYSROOT_USR}"
