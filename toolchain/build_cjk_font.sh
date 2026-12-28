#!/bin/bash
# FILE: toolchain/build_cjk_font.sh
# Install WenQuanYi Micro Hei (Apache 2.0 or GPLv3 with the font exception), the desktop's
# Chinese face, into build/fonts/wqy. It comes from Debian's package of the 0.2.0-beta release.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
OUT_DIR="${ROOT_DIR}/build/fonts/wqy"

DEB="fonts-wqy-microhei_0.2.0-beta-3.1_all.deb"
URL="https://deb.debian.org/debian/pool/main/f/fonts-wqy-microhei/${DEB}"
SHA256=239163df984eea5c9da3b551aee374936222cdbd67f1a1be3cdcf3d76143ad66
SRC="${THIRD_PARTY}/${DEB}"

mkdir -p "${THIRD_PARTY}" "${OUT_DIR}"
if [ ! -f "${SRC}" ]; then
    curl -fSL "${URL}" -o "${SRC}.part"
    mv "${SRC}.part" "${SRC}"
fi
vos_sha256_check "${SHA256}" "${SRC}"

TMP="$(mktemp -d)"
trap 'rm -r "${TMP}"' EXIT
# A .deb is an ar archive; the files are in data.tar.xz
(cd "${TMP}" && ar x "${SRC}" data.tar.xz && tar -xJf data.tar.xz \
    ./usr/share/fonts/truetype/wqy/wqy-microhei.ttc ./usr/share/doc/fonts-wqy-microhei/copyright)
cp -f "${TMP}/usr/share/fonts/truetype/wqy/wqy-microhei.ttc" "${OUT_DIR}/wqy-microhei.ttc"
cp -f "${TMP}/usr/share/doc/fonts-wqy-microhei/copyright" "${OUT_DIR}/COPYRIGHT"
echo "==> WenQuanYi Micro Hei installed in ${OUT_DIR}"
