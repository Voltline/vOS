#!/bin/bash
# FILE: toolchain/build_fonts.sh
# Download pinned open-licence font archives (Inter v4.1 and JetBrains Mono v2.304) and extract
# only the static TTF weights used by the vOS desktop into build/fonts/{inter,jetbrains-mono}.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"

INTER_VER=4.1
INTER_URL="https://github.com/rsms/inter/releases/download/v${INTER_VER}/Inter-${INTER_VER}.zip"
INTER_SHA256="9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e"
INTER_ZIP="${THIRD_PARTY}/Inter-${INTER_VER}.zip"
INTER_OUT="${ROOT_DIR}/build/fonts/inter"

JBMONO_VER=2.304
JBMONO_URL="https://github.com/JetBrains/JetBrainsMono/releases/download/v${JBMONO_VER}/JetBrainsMono-${JBMONO_VER}.zip"
JBMONO_SHA256="6f6376c6ed2960ea8a963cd7387ec9d76e3f629125bc33d1fdcd7eb7012f7bbf"
JBMONO_ZIP="${THIRD_PARTY}/JetBrainsMono-${JBMONO_VER}.zip"
JBMONO_OUT="${ROOT_DIR}/build/fonts/jetbrains-mono"

mkdir -p "${THIRD_PARTY}" "${INTER_OUT}" "${JBMONO_OUT}"

fetch() { # url file sha256
    if [ ! -f "$2" ]; then
        echo "==> Downloading $(basename "$2")"
        curl -fL "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    vos_sha256_check "$3" "$2"
}

fetch "${INTER_URL}" "${INTER_ZIP}" "${INTER_SHA256}"
fetch "${JBMONO_URL}" "${JBMONO_ZIP}" "${JBMONO_SHA256}"

unzip -o -j -q "${INTER_ZIP}" \
    "extras/ttf/Inter-Regular.ttf" \
    "extras/ttf/Inter-Medium.ttf" \
    "extras/ttf/Inter-SemiBold.ttf" \
    "extras/ttf/Inter-Bold.ttf" \
    "LICENSE.txt" \
    -d "${INTER_OUT}"

unzip -o -j -q "${JBMONO_ZIP}" \
    "fonts/ttf/JetBrainsMono-Regular.ttf" \
    "fonts/ttf/JetBrainsMono-Bold.ttf" \
    "OFL.txt" \
    -d "${JBMONO_OUT}"

echo "==> Inter ${INTER_VER} in ${INTER_OUT}, JetBrains Mono ${JBMONO_VER} in ${JBMONO_OUT}"
ls -lh "${INTER_OUT}" "${JBMONO_OUT}"
