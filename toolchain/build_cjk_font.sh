#!/bin/bash
# FILE: toolchain/build_cjk_font.sh
# Install the desktop's two Chinese fonts, chosen in Settings, Appearance (chinese_font):
#
#   HarmonyOS Sans SC Regular, Medium and Bold (the default)   build/fonts/harmonyos-sans
#     Huawei's licence lets them be bundled with software, unmodified, with the copyright
#     notice and agreement kept (LICENSE.txt) and a notice in the software that they are used
#     (Settings, About). Only these files are fetched from Huawei's 52 MB archive, with byte
#     ranges.
#   LXGW Neo XiHei 1.309, one weight (IPA Font License 1.0)    build/fonts/lxgw-neo-xihei

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
FONTS="${ROOT_DIR}/build/fonts"

HOS_CACHE="${THIRD_PARTY}/harmonyos-sans"
HOS_URL="https://developer.huawei.com/images/download/general/HarmonyOS-Sans.zip"
HOS_FILES=(HarmonyOS_Sans_SC_Regular.ttf HarmonyOS_Sans_SC_Medium.ttf HarmonyOS_Sans_SC_Bold.ttf LICENSE.txt)
HOS_SHA256=(
    297b088424be212207df2ce8b98e335468b782aa6b96832af0b8b773d711e2b1
    6ed1553edccddc48eb27ff25d134a4a715cf54211238d4840b3038576cba1944
    43a424b85e47fb53a17b3b32026a71801f86f8e022ca6798d186b47d39fa5f01
    b2ffec0e6269ee41c3b5fc0345ab37600b46d66ebea6c9c58ff37f517bdfa164
)

NEO_VER=1.309
NEO_URL="https://github.com/lxgw/LxgwNeoXiHei/releases/download/v${NEO_VER}/LXGWNeoXiHei.ttf"
NEO_SHA256=2e938517d1bb2d23c452829bac6c2830a4577d9eebbad22445c5c4191eb4308f
NEO_LICENSE_URL="https://raw.githubusercontent.com/lxgw/LxgwNeoXiHei/v${NEO_VER}/LICENSE.md"
NEO_LICENSE_SHA256=bce9800ab47cd0961c2a536d5ecfb983442d58eec1db5ff88a5f1a8d1c682367

mkdir -p "${HOS_CACHE}" "${FONTS}/harmonyos-sans" "${FONTS}/lxgw-neo-xihei"

fetch() { # url file sha256
    if [ ! -f "$2" ]; then
        echo "==> Downloading $(basename "$2")"
        # Retried: a TLS handshake to GitHub can fail once and work the next time
        curl -fL --retry 4 --retry-delay 2 --retry-all-errors "$1" -o "$2.part"
        mv "$2.part" "$2"
    fi
    vos_sha256_check "$3" "$2"
}

need=()
for f in "${HOS_FILES[@]}"; do
    [ -f "${HOS_CACHE}/${f}" ] || need+=("HarmonyOS_Sans_SC/${f}")
done
if [ "${#need[@]}" -gt 0 ]; then
    echo "==> Downloading HarmonyOS Sans SC"
    python3 -I "${ROOT_DIR}/toolchain/zip_fetch.py" "${HOS_URL}" "${HOS_CACHE}" "${need[@]}"
fi
for i in "${!HOS_FILES[@]}"; do
    vos_sha256_check "${HOS_SHA256[$i]}" "${HOS_CACHE}/${HOS_FILES[$i]}"
    cp -f "${HOS_CACHE}/${HOS_FILES[$i]}" "${FONTS}/harmonyos-sans/${HOS_FILES[$i]}"
done

fetch "${NEO_URL}" "${THIRD_PARTY}/LXGWNeoXiHei-v${NEO_VER}.ttf" "${NEO_SHA256}"
fetch "${NEO_LICENSE_URL}" "${THIRD_PARTY}/LXGWNeoXiHei-v${NEO_VER}-LICENSE.md" "${NEO_LICENSE_SHA256}"
cp -f "${THIRD_PARTY}/LXGWNeoXiHei-v${NEO_VER}.ttf" "${FONTS}/lxgw-neo-xihei/LXGWNeoXiHei.ttf"
cp -f "${THIRD_PARTY}/LXGWNeoXiHei-v${NEO_VER}-LICENSE.md" "${FONTS}/lxgw-neo-xihei/LICENSE.md"

echo "==> HarmonyOS Sans SC and LXGW Neo XiHei ${NEO_VER} installed in ${FONTS}"
