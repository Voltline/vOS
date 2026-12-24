#!/bin/bash
# FILE: toolchain/build_llc_lld_target.sh
# Cross-compile minimal single-threaded llc (with the VOS_ARCH back end only) and ld.lld (ELF)
# for native end-to-end self-hosting inside vOS.

set -euo pipefail

LLVM_TAG="llvmorg-19.1.7"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
LLVM_REPO="${WORK_DIR}/llvm-runtimes"
NATIVE_BUILD="${WORK_DIR}/llvm-native-tblgen"
TARGET_BUILD="${WORK_DIR}/llvm-${VOS_TAG}-build"
OUT_LLC="${1:-${VOS_OUT}/user_llc.elf}"
OUT_LLD="${2:-${VOS_OUT}/user_lld.elf}"

if [ -x /Library/Developer/CommandLineTools/usr/bin/git ]; then
    GIT_BIN="/Library/Developer/CommandLineTools/usr/bin/git"
else
    GIT_BIN="git"
fi

CMAKE_BIN="$(command -v cmake || echo /opt/homebrew/bin/cmake)"
NINJA_BIN="$(command -v ninja || echo /opt/homebrew/bin/ninja)"
STRIP_BIN="/opt/homebrew/opt/llvm/bin/llvm-strip"
JOBS="${JOBS:-8}"

# 1. Ensure lld + llvm + cmake are checked out
if [ ! -d "${LLVM_REPO}/lld" ] || [ ! -d "${LLVM_REPO}/llvm" ]; then
    echo "==> Extending sparse checkout of ${LLVM_TAG} with lld + llvm + cmake"
    if [ ! -d "${LLVM_REPO}/.git" ]; then
        rm -rf "${LLVM_REPO}"
        "${GIT_BIN}" clone --depth 1 --filter=blob:none --sparse --branch "${LLVM_TAG}" \
            https://github.com/llvm/llvm-project.git "${LLVM_REPO}"
    fi
    "${GIT_BIN}" -C "${LLVM_REPO}" sparse-checkout add lld llvm cmake
fi

TBLGEN_BIN="${NATIVE_BUILD}/bin/llvm-tblgen"
if [ ! -x "${TBLGEN_BIN}" ]; then
    "${ROOT_DIR}/toolchain/build_llvm_target.sh"
fi

# 2. Reconfigure cross-build with lld enabled and tools enabled (we only build llc & lld targets)
echo "==> Configuring ${VOS_ARCH} LLVM (${VOS_LLVM_TARGET}) + lld cross-build"
"${CMAKE_BIN}" -G Ninja -S "${LLVM_REPO}/llvm" -B "${TARGET_BUILD}" \
    -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DLLVM_TABLEGEN="${TBLGEN_BIN}" \
    -DLLVM_HOST_TRIPLE="${VOS_TRIPLE}" \
    -DLLVM_DEFAULT_TARGET_TRIPLE="${VOS_TRIPLE}" \
    -DLLVM_TARGETS_TO_BUILD="${VOS_LLVM_TARGET}" \
    -DLLVM_ENABLE_PROJECTS="lld" \
    -DLLVM_ENABLE_THREADS=OFF \
    -DLLVM_ENABLE_PIC=OFF \
    -DLLVM_ENABLE_ZLIB=OFF \
    -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_LIBXML2=OFF \
    -DLLVM_ENABLE_TERMINFO=OFF \
    -DLLVM_ENABLE_LIBEDIT=OFF \
    -DLLVM_ENABLE_CURL=OFF \
    -DLLVM_ENABLE_HTTPLIB=OFF \
    -DLLVM_ENABLE_BACKTRACES=OFF \
    -DLLVM_ENABLE_CRASH_OVERRIDES=OFF \
    -DLLVM_INCLUDE_BENCHMARKS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_DOCS=OFF \
    -DLLVM_BUILD_TOOLS=ON \
    -DLLVM_BUILD_UTILS=OFF \
    -DLLVM_BUILD_RUNTIMES=OFF \
    -DHAVE_POSIX_REGEX=1 \
    -DHAVE_STEADY_CLOCK=1 \
    -DHAVE_BACKTRACE=0 \
    -DHAVE_DLOPEN=0 \
    -DHAVE_MALLINFO=0 \
    -DHAVE_MALLINFO2=0

echo "==> Building native ${VOS_ARCH} llc and lld"
"${NINJA_BIN}" -C "${TARGET_BUILD}" -j "${JOBS}" llc lld

mkdir -p "$(dirname "${OUT_LLC}")" "$(dirname "${OUT_LLD}")"
cp "${TARGET_BUILD}/bin/llc" "${OUT_LLC}"
cp "${TARGET_BUILD}/bin/lld" "${OUT_LLD}"

if [ -x "${STRIP_BIN}" ]; then
    "${STRIP_BIN}" --strip-debug "${OUT_LLC}"
    "${STRIP_BIN}" --strip-debug "${OUT_LLD}"
fi

echo "==> Built native ${VOS_ARCH} llc and ld.lld:"
ls -lh "${OUT_LLC}" "${OUT_LLD}"
