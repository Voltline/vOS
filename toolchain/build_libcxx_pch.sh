#!/bin/bash
# FILE: toolchain/build_libcxx_pch.sh
# Build relocatable precompiled libc++ headers (vos_std.hpp.pch and vos_std.O2.hpp.pch)
# using the host LLVM 19.1.7 clang so native clang++ on vOS can skip re-parsing standard
# C++ headers via `-include-pch /usr/include/c++/v1/vos_std.hpp.pch`.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
NATIVE_BUILD="${WORK_DIR}/llvm-native-tblgen"
HOST_CLANG="${NATIVE_BUILD}/bin/clang"
NINJA_BIN="$(command -v ninja || echo /opt/homebrew/bin/ninja)"
JOBS="${JOBS:-8}"
OUT_DIR="${VOS_OUT}/clang-pch"
CLANG_RES="${VOS_OUT}/clang-root/lib/clang/19"

if [ ! -x "${HOST_CLANG}" ]; then
    echo "==> Building host clang-19 for relocatable PCH generation"
    "${NINJA_BIN}" -C "${NATIVE_BUILD}" -j "${JOBS}" clang
fi

# Stage a clean sysroot view whose layout matches vOS's `/` so --relocatable-pch records
# paths relative to the sysroot (usr/include/... and usr/lib/clang/19/include/...).
# Use real copies (APFS clone on macOS) and pwd -P so realpath stays inside STAGE.
STAGE_RAW="$(mktemp -d "${TMPDIR:-/tmp}/vos-pch-stage.XXXXXX")"
STAGE="$(cd "${STAGE_RAW}" && pwd -P)"
trap 'rm -rf "${STAGE}"' EXIT

mkdir -p "${STAGE}/usr/lib/clang/19"
if cp -Rc "${VOS_SYSROOT}/usr/include" "${STAGE}/usr/include" 2>/dev/null; then
    cp -Rc "${CLANG_RES}/include" "${STAGE}/usr/lib/clang/19/include"
else
    cp -R "${VOS_SYSROOT}/usr/include" "${STAGE}/usr/include"
    cp -R "${CLANG_RES}/include" "${STAGE}/usr/lib/clang/19/include"
fi
cp "${ROOT_DIR}/toolchain/vos_std.hpp" "${STAGE}/usr/include/c++/v1/vos_std.hpp"

mkdir -p "${OUT_DIR}"
cp "${ROOT_DIR}/toolchain/vos_std.hpp" "${OUT_DIR}/vos_std.hpp"

COMMON_FLAGS=(
    --target="${VOS_TRIPLE}"
    --sysroot="${STAGE}"
    -isysroot "${STAGE}"
    -resource-dir="${STAGE}/usr/lib/clang/19"
    -stdlib=libc++
    --rtlib=compiler-rt
    -fpch-validate-input-files-content
    -Xclang -relocatable-pch
    -x c++-header
)

echo "==> Building libc++ PCH (${VOS_ARCH}, -O0)"
"${HOST_CLANG}" "${COMMON_FLAGS[@]}" -O0 "${STAGE}/usr/include/c++/v1/vos_std.hpp" -o "${OUT_DIR}/vos_std.hpp.pch"

echo "==> Building libc++ PCH (${VOS_ARCH}, -O2)"
"${HOST_CLANG}" "${COMMON_FLAGS[@]}" -O2 "${STAGE}/usr/include/c++/v1/vos_std.hpp" -o "${OUT_DIR}/vos_std.O2.hpp.pch"

# Validate PCH inputs by content hash rather than mtime (mkvfs stamps image build time).
for drv in clang++ c++; do
    printf '%s\n%s\n' \
        '# vOS: dynamic linking by default; pass -static for a static program' \
        '-fpch-validate-input-files-content' \
        > "${VOS_OUT}/clang-root/bin/${VOS_TRIPLE}-${drv}.cfg"
done

ls -lh "${OUT_DIR}/vos_std.hpp.pch" "${OUT_DIR}/vos_std.O2.hpp.pch"
