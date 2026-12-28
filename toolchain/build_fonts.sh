#!/bin/bash
# FILE: toolchain/build_fonts.sh
# Download pinned open-licence fonts and install the static weights the vOS desktop uses:
#   Source Sans 3 3.052R      the interface              build/fonts/source-sans
#   Noto Sans Mono 2.0        terminals and code         build/fonts/noto-mono
#   Inconsolata 3.000         the other terminal font    build/fonts/inconsolata
# (Chinese comes from build_cjk_font.sh.)

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
FONTS="${ROOT_DIR}/build/fonts"

SANS_VER=3.052R
SANS_URL="https://github.com/adobe-fonts/source-sans/releases/download/${SANS_VER}/TTF-source-sans-${SANS_VER}.zip"
SANS_SHA256="1b0dd1ec44b39f1dd98bbd153a1a3815f083639874ddee02c842bd601bad3d21"
SANS_ZIP="${THIRD_PARTY}/TTF-source-sans-${SANS_VER}.zip"
SANS_LICENSE_URL="https://raw.githubusercontent.com/adobe-fonts/source-sans/${SANS_VER}/LICENSE.md"
SANS_LICENSE_SHA256="89ad2c4f66dd29127527493e729c31e731f111cf10faf5774c3db9275ed0c22c"
SANS_LICENSE="${THIRD_PARTY}/SourceSans3-${SANS_VER}-LICENSE.md"

# Noto's static builds, at a fixed commit of the Noto fonts site
NOTO_COMMIT=08a5a5754f1c3f50860e46818dcc46c8f0878099
NOTO_BASE="https://raw.githubusercontent.com/notofonts/notofonts.github.io/${NOTO_COMMIT}/fonts"
MONO_REGULAR_SHA256="db4d43374dcaf3d613296f6305c98b6c6a6a479fafa0c59fc4b5f3d3fafbf7d0"
MONO_BOLD_SHA256="036922e0b16d008fec7ced395a26c8bc6b110cc15cdb8b7757c433ff1864959b"
MONO_LICENSE_SHA256="f2095b08bed08b23a6fe26112fcd679a2bee3f002eef077eb05d215ed1051bd8"

INCON_VER=3.000
INCON_URL="https://github.com/googlefonts/Inconsolata/releases/download/v${INCON_VER}"
INCON_SHA256="626e8ee07501dbb544b50aa59ac2e4b9ec86b810670158a59c7a3cbaf475548a"
INCON_ZIP="${THIRD_PARTY}/Inconsolata-${INCON_VER}-fonts_ttf.zip"
INCON_LICENSE_SHA256="5d362a6f8690517fd9a5573128a081d8bbbb2f92714cf00556e08fbbe9600426"
INCON_LICENSE="${THIRD_PARTY}/Inconsolata-${INCON_VER}-OFL.txt"

mkdir -p "${THIRD_PARTY}" "${FONTS}/source-sans" "${FONTS}/noto-mono" "${FONTS}/inconsolata"

fetch() { # url file sha256
    if [ ! -f "$2" ]; then
        echo "==> Downloading $(basename "$2")"
        # Retried: a TLS handshake to GitHub can fail once and work the next time
        curl -fL --retry 4 --retry-delay 2 --retry-all-errors "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    vos_sha256_check "$3" "$2"
}

fetch "${SANS_URL}" "${SANS_ZIP}" "${SANS_SHA256}"
fetch "${SANS_LICENSE_URL}" "${SANS_LICENSE}" "${SANS_LICENSE_SHA256}"
fetch "${NOTO_BASE}/NotoSansMono/hinted/ttf/NotoSansMono-Regular.ttf" \
    "${THIRD_PARTY}/NotoSansMono-Regular-${NOTO_COMMIT}.ttf" "${MONO_REGULAR_SHA256}"
fetch "${NOTO_BASE}/NotoSansMono/hinted/ttf/NotoSansMono-Bold.ttf" \
    "${THIRD_PARTY}/NotoSansMono-Bold-${NOTO_COMMIT}.ttf" "${MONO_BOLD_SHA256}"
fetch "${NOTO_BASE}/LICENSE" "${THIRD_PARTY}/NotoSansMono-OFL.txt" "${MONO_LICENSE_SHA256}"
fetch "${INCON_URL}/fonts_ttf.zip" "${INCON_ZIP}" "${INCON_SHA256}"
fetch "${INCON_URL}/OFL.txt" "${INCON_LICENSE}" "${INCON_LICENSE_SHA256}"

unzip -o -j -q "${SANS_ZIP}" \
    "TTF/SourceSans3-Regular.ttf" \
    "TTF/SourceSans3-Medium.ttf" \
    "TTF/SourceSans3-Semibold.ttf" \
    "TTF/SourceSans3-Bold.ttf" \
    -d "${FONTS}/source-sans"
cp -f "${SANS_LICENSE}" "${FONTS}/source-sans/LICENSE.md"

cp -f "${THIRD_PARTY}/NotoSansMono-Regular-${NOTO_COMMIT}.ttf" "${FONTS}/noto-mono/NotoSansMono-Regular.ttf"
cp -f "${THIRD_PARTY}/NotoSansMono-Bold-${NOTO_COMMIT}.ttf" "${FONTS}/noto-mono/NotoSansMono-Bold.ttf"
cp -f "${THIRD_PARTY}/NotoSansMono-OFL.txt" "${FONTS}/noto-mono/OFL.txt"

unzip -o -j -q "${INCON_ZIP}" \
    "fonts/ttf/Inconsolata-Regular.ttf" \
    "fonts/ttf/Inconsolata-Bold.ttf" \
    -d "${FONTS}/inconsolata"
cp -f "${INCON_LICENSE}" "${FONTS}/inconsolata/OFL.txt"

echo "==> Source Sans 3 ${SANS_VER}, Noto Sans Mono and Inconsolata ${INCON_VER} in ${FONTS}"
ls -lh "${FONTS}/source-sans" "${FONTS}/noto-mono" "${FONTS}/inconsolata"
