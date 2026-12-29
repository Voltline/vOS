#!/bin/bash
# FILE: toolchain/build_cjk_font.sh
# Install the interface font and the Chinese fonts, chosen in Settings, Appearance (chinese_font):
#
#   MiSans Regular, Medium and Semibold (the interface, and its Chinese the default)
#                                                               build/fonts/misans
#     Xiaomi's MiSans agreement (https://hyperos.mi.com/font/, Download) lets them be used free
#     in software, unmodified and not distributed on their own, with a notice in the software
#     that MiSans is used (Settings, About). Only these files are fetched from Xiaomi's 54 MB
#     archive, with byte ranges; the fonts are never kept in this repository.
#   HarmonyOS Sans SC Regular, Medium and Bold                 build/fonts/harmonyos-sans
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

MI_CACHE="${THIRD_PARTY}/misans"
MI_URL="https://cdn.cnbj1.fds.api.mi-img.com/vipmlmodel/font/MiSans/MiSans.zip"
MI_FILES=(MiSans-Regular.ttf MiSans-Medium.ttf MiSans-Semibold.ttf)
MI_SHA256=(
    7172aa1b5c703780ee12df3fe4c50481dde01f3b125a045a398000a88d032ae5
    93528275ee67039c1daeb2ef700625bcf72abab2d3f97e1b6afae6273b579fc1
    7143f0160b52fa639c464f8dc904f01e1c1d28a6c514dd8d1fb99fcf28886258
)

NEO_VER=1.309
NEO_URL="https://github.com/lxgw/LxgwNeoXiHei/releases/download/v${NEO_VER}/LXGWNeoXiHei.ttf"
NEO_SHA256=2e938517d1bb2d23c452829bac6c2830a4577d9eebbad22445c5c4191eb4308f
NEO_LICENSE_URL="https://raw.githubusercontent.com/lxgw/LxgwNeoXiHei/v${NEO_VER}/LICENSE.md"
NEO_LICENSE_SHA256=bce9800ab47cd0961c2a536d5ecfb983442d58eec1db5ff88a5f1a8d1c682367

mkdir -p "${MI_CACHE}" "${HOS_CACHE}" "${FONTS}/misans" "${FONTS}/harmonyos-sans" "${FONTS}/lxgw-neo-xihei"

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
for f in "${MI_FILES[@]}"; do
    [ -f "${MI_CACHE}/${f}" ] || need+=("${f}")
done
if [ "${#need[@]}" -gt 0 ]; then
    echo "==> Downloading MiSans"
    python3 -I "${ROOT_DIR}/toolchain/zip_fetch.py" "${MI_URL}" "${MI_CACHE}" "${need[@]}"
fi
for i in "${!MI_FILES[@]}"; do
    vos_sha256_check "${MI_SHA256[$i]}" "${MI_CACHE}/${MI_FILES[$i]}"
    cp -f "${MI_CACHE}/${MI_FILES[$i]}" "${FONTS}/misans/${MI_FILES[$i]}"
done
cat > "${FONTS}/misans/NOTICE.txt" <<'EOF'
MiSans
Copyright (c) Beijing Xiaomi Mobile Software Co., Ltd. All rights reserved.

This system uses MiSans, under Xiaomi's MiSans Font Intellectual Property License Agreement
(《MiSans 字体知识产权许可协议》), shown with the download at https://hyperos.mi.com/font/.
The font files are unmodified and are installed only as part of this system: they may not be
distributed, sold or lent on their own.
EOF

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

echo "==> MiSans, HarmonyOS Sans SC and LXGW Neo XiHei ${NEO_VER} installed in ${FONTS}"
