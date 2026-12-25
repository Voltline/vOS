#!/bin/bash
# FILE: toolchain/build_doas.sh
# Cross-compile OpenDoas 6.8.2 (static, shadow auth, no PAM) for vOS (VOS_ARCH).

set -euo pipefail

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS MAKEFLAGS MFLAGS

DOAS_VER="6.8.2"
DOAS_TARBALL="opendoas-${DOAS_VER}.tar.gz"
DOAS_SHA256="28dca29adec5f4336465812d9e2243f599e62a78903de71c24f0cd6fe667edac"
DOAS_URL="https://github.com/Duncaen/OpenDoas/releases/download/v${DOAS_VER}/${DOAS_TARBALL}"

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"

THIRD_PARTY="${ROOT_DIR}/build/third_party"
SRC_DIR="${THIRD_PARTY}/opendoas-${DOAS_VER}"
BLD_DIR="${THIRD_PARTY}/opendoas-${VOS_TAG}-build"
OUT_ELF="${1:-${VOS_OUT}/user_doas.elf}"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"

if [ -x /opt/homebrew/opt/bison/bin/bison ]; then
    YACC_BIN="/opt/homebrew/opt/bison/bin/bison -y"
else
    YACC_BIN="$(command -v yacc || command -v bison) -y"
fi
if [ -x /opt/homebrew/opt/llvm/bin/llvm-strip ]; then
    STRIP_BIN="/opt/homebrew/opt/llvm/bin/llvm-strip"
else
    STRIP_BIN="$(command -v llvm-strip || command -v strip)"
fi

mkdir -p "${THIRD_PARTY}" "$(dirname "${OUT_ELF}")"

if [ ! -f "${THIRD_PARTY}/${DOAS_TARBALL}" ]; then
    echo "==> Downloading ${DOAS_URL}"
    curl -fL --retry 2 -o "${THIRD_PARTY}/${DOAS_TARBALL}.tmp" "${DOAS_URL}"
    mv "${THIRD_PARTY}/${DOAS_TARBALL}.tmp" "${THIRD_PARTY}/${DOAS_TARBALL}"
fi

actual_sha="$(shasum -a 256 "${THIRD_PARTY}/${DOAS_TARBALL}" | awk '{print $1}')"
if [ "${actual_sha}" != "${DOAS_SHA256}" ]; then
    echo "Error: SHA-256 mismatch for ${DOAS_TARBALL}: got ${actual_sha}, expected ${DOAS_SHA256}" >&2
    exit 1
fi

if [ ! -d "${SRC_DIR}" ]; then
    tar -xzf "${THIRD_PARTY}/${DOAS_TARBALL}" -C "${THIRD_PARTY}"
fi

rm -rf "${BLD_DIR}"
cp -R "${SRC_DIR}" "${BLD_DIR}"

echo "==> Building OpenDoas ${DOAS_VER} (${VOS_ARCH})"
(
    cd "${BLD_DIR}"
    CC="${VOS_CC}" YACC="${YACC_BIN}" CFLAGS="-O2 -fno-stack-protector" \
        ./configure \
        --host="${VOS_TRIPLE}" \
        --prefix=/usr \
        --sysconfdir=/etc \
        --without-pam \
        --enable-static
    # Ensure yacc uses our bison
    make -j1 YACC="${YACC_BIN}" CC="${VOS_CC}" doas
)

cp "${BLD_DIR}/doas" "${OUT_ELF}"
"${STRIP_BIN}" "${OUT_ELF}"
echo "==> Built ${VOS_ARCH} OpenDoas -> ${OUT_ELF}"
ls -lh "${OUT_ELF}"
