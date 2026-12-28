#!/bin/bash
# FILE: toolchain/build_ca_certs.sh
# Install the pinned Mozilla CA certificate bundle for OpenSSL / Python HTTPS on vOS.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
OUT_DIR="${ROOT_DIR}/build/ssl/certs"

NAME=cacert-2024-12-31.pem
SHA256=a3f328c21e39ddd1f2be1cea43ac0dec819eaa20a90425d7da901a11531b3aa5
SRC="${THIRD_PARTY}/${NAME}"

mkdir -p "${THIRD_PARTY}" "${OUT_DIR}"
if [ ! -f "${SRC}" ]; then
    curl -fSL --retry 3 "https://curl.se/ca/${NAME}" -o "${SRC}.part"
    mv "${SRC}.part" "${SRC}"
fi
vos_sha256_check "${SHA256}" "${SRC}"
cp "${SRC}" "${OUT_DIR}/ca-certificates.crt"
echo "==> CA bundle ${NAME} installed in ${OUT_DIR}/ca-certificates.crt"
