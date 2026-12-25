#!/bin/bash
# FILE: toolchain/build_dropbear.sh
# Cross-compile Dropbear 2024.86 SSH server and client (multi-call static binary:
# dropbear, dbclient, dropbearkey, scp) for vOS (VOS_ARCH).

set -euo pipefail

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS MAKEFLAGS MFLAGS

DROPBEAR_VER="2024.86"
DROPBEAR_TARBALL="dropbear-${DROPBEAR_VER}.tar.bz2"
DROPBEAR_SHA256="e78936dffc395f2e0db099321d6be659190966b99712b55c530dd0a1822e0a5e"
DROPBEAR_URL="https://matt.ucc.asn.au/dropbear/releases/${DROPBEAR_TARBALL}"

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"

THIRD_PARTY="${ROOT_DIR}/build/third_party"
SRC_DIR="${THIRD_PARTY}/dropbear-${DROPBEAR_VER}"
BLD_DIR="${THIRD_PARTY}/dropbear-${VOS_TAG}-build"
OUT_ELF="${1:-${VOS_OUT}/user_dropbear.elf}"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"
JOBS="${JOBS:-8}"

if [ -x /opt/homebrew/opt/llvm/bin/llvm-ar ]; then
    AR_BIN="/opt/homebrew/opt/llvm/bin/llvm-ar"
    RANLIB_BIN="/opt/homebrew/opt/llvm/bin/llvm-ranlib"
    STRIP_BIN="/opt/homebrew/opt/llvm/bin/llvm-strip"
else
    AR_BIN="$(command -v llvm-ar || command -v ar)"
    RANLIB_BIN="$(command -v llvm-ranlib || command -v ranlib)"
    STRIP_BIN="$(command -v llvm-strip || command -v strip)"
fi

mkdir -p "${THIRD_PARTY}" "$(dirname "${OUT_ELF}")"

if [ ! -f "${THIRD_PARTY}/${DROPBEAR_TARBALL}" ]; then
    echo "==> Downloading ${DROPBEAR_URL}"
    curl -fL --retry 2 -o "${THIRD_PARTY}/${DROPBEAR_TARBALL}.tmp" "${DROPBEAR_URL}"
    mv "${THIRD_PARTY}/${DROPBEAR_TARBALL}.tmp" "${THIRD_PARTY}/${DROPBEAR_TARBALL}"
fi

actual_sha="$(shasum -a 256 "${THIRD_PARTY}/${DROPBEAR_TARBALL}" | awk '{print $1}')"
if [ "${actual_sha}" != "${DROPBEAR_SHA256}" ]; then
    echo "Error: SHA-256 mismatch for ${DROPBEAR_TARBALL}: got ${actual_sha}, expected ${DROPBEAR_SHA256}" >&2
    exit 1
fi

if [ ! -d "${SRC_DIR}" ]; then
    tar -xjf "${THIRD_PARTY}/${DROPBEAR_TARBALL}" -C "${THIRD_PARTY}"
fi

rm -rf "${BLD_DIR}"
mkdir -p "${BLD_DIR}"

echo "==> Configuring & building Dropbear ${DROPBEAR_VER} (${VOS_ARCH} multi-call static)"
(
    cd "${BLD_DIR}"
    "${SRC_DIR}/configure" \
        --host="${VOS_TRIPLE}" \
        --prefix=/usr \
        --enable-static \
        --disable-zlib \
        --disable-lastlog \
        --disable-utmp \
        --disable-utmpx \
        --disable-wtmp \
        --disable-wtmpx \
        CC="${VOS_CC}" \
        AR="${AR_BIN}" \
        RANLIB="${RANLIB_BIN}" \
        CFLAGS="-O2 -fno-stack-protector -ffunction-sections -fdata-sections" \
        LDFLAGS="-Wl,--gc-sections"

    # Enable password auth, ed25519 host keys, and standard vOS PATH
    cat > localoptions.h << 'EOF'
#define DEFAULT_PATH "/usr/vos/bin:/usr/bin:/bin"
#define DEFAULT_ROOT_PATH "/usr/vos/bin:/usr/sbin:/usr/bin:/sbin:/bin"
#define DROPBEAR_CLI_PASSWORD_AUTH 1
#define DROPBEAR_SVR_PASSWORD_AUTH 1
#define DROPBEAR_ED25519 1
#define DROPBEAR_ECDSA 1
#define DROPBEAR_RSA 1
#define DROPBEAR_DSS 0
#define DROPBEAR_SMALL_CODE 1
EOF

    make -j"${JOBS}" PROGRAMS="dropbear dbclient dropbearkey scp" MULTI=1
)

cp "${BLD_DIR}/dropbearmulti" "${OUT_ELF}"
"${STRIP_BIN}" "${OUT_ELF}"
echo "==> Built ${VOS_ARCH} Dropbear -> ${OUT_ELF}"
ls -lh "${OUT_ELF}"
