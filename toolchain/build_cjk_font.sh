#!/bin/bash
# FILE: toolchain/build_cjk_font.sh
# Install single-weight Noto Sans CJK SC Regular (.otf) into build/fonts/noto-cjk.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
OUT_DIR="${ROOT_DIR}/build/fonts/noto-cjk"

SHA256=2c76254f6fc379fddfce0a7e84fb5385bb135d3e399294f6eeb6680d0365b74b
NAME="NotoSansCJKsc-Regular.otf"
SRC="${THIRD_PARTY}/${NAME}"

mkdir -p "${THIRD_PARTY}" "${OUT_DIR}"
if [ ! -f "${SRC}" ]; then
    curl -fSL "https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/${NAME}" -o "${SRC}.part"
    mv "${SRC}.part" "${SRC}"
fi
vos_sha256_check "${SHA256}" "${SRC}"
cp -f "${SRC}" "${OUT_DIR}/${NAME}"
echo "==> ${NAME} installed in ${OUT_DIR}"
