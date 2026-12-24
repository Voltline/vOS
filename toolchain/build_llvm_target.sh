#!/bin/bash
# FILE: toolchain/build_llvm_target.sh
# Cross-compile minimal single-threaded LLVM 19.1.7 core libraries (IR + BitWriter + Support)
# for vOS (VOS_ARCH; musl + libc++ static sysroot) to host native vlangc on vOS.

set -euo pipefail

LLVM_TAG="llvmorg-19.1.7"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
LLVM_REPO="${WORK_DIR}/llvm-runtimes"
NATIVE_BUILD="${WORK_DIR}/llvm-native-tblgen"
TARGET_BUILD="${WORK_DIR}/llvm-${VOS_TAG}-build"
LLVM_PREFIX="${VOS_SYSROOT}/usr/llvm"

if [ -x /Library/Developer/CommandLineTools/usr/bin/git ]; then
    GIT_BIN="/Library/Developer/CommandLineTools/usr/bin/git"
else
    GIT_BIN="git"
fi

if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    HOST_CC="/opt/homebrew/opt/llvm/bin/clang"
    HOST_CXX="/opt/homebrew/opt/llvm/bin/clang++"
else
    HOST_CC="$(command -v clang)"
    HOST_CXX="$(command -v clang++)"
fi

CMAKE_BIN="$(command -v cmake || echo /opt/homebrew/bin/cmake)"
NINJA_BIN="$(command -v ninja || echo /opt/homebrew/bin/ninja)"
JOBS="${JOBS:-8}"

mkdir -p "${WORK_DIR}" "${NATIVE_BUILD}" "${TARGET_BUILD}" "${LLVM_PREFIX}/include" "${LLVM_PREFIX}/lib"

# 1. Ensure llvm + cmake directories are checked out in our llvmorg-19.1.7 sparse repo
if [ ! -d "${LLVM_REPO}/llvm" ] || [ ! -d "${LLVM_REPO}/cmake" ]; then
    echo "==> Extending sparse checkout of ${LLVM_TAG} with llvm + cmake"
    if [ ! -d "${LLVM_REPO}/.git" ]; then
        rm -rf "${LLVM_REPO}"
        "${GIT_BIN}" clone --depth 1 --filter=blob:none --sparse --branch "${LLVM_TAG}" \
            https://github.com/llvm/llvm-project.git "${LLVM_REPO}"
    fi
    "${GIT_BIN}" -C "${LLVM_REPO}" sparse-checkout add llvm cmake
fi

HOST_SYSROOT_FLAG=()
if [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk ]; then
    HOST_SYSROOT_FLAG=(-DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
fi

# 2. Build native llvm-tblgen (matching 19.1.7 .td syntax)
TBLGEN_BIN="${NATIVE_BUILD}/bin/llvm-tblgen"
if [ ! -x "${TBLGEN_BIN}" ]; then
    echo "==> Building host llvm-tblgen (${LLVM_TAG})"
    "${CMAKE_BIN}" -G Ninja -S "${LLVM_REPO}/llvm" -B "${NATIVE_BUILD}" \
        "${HOST_SYSROOT_FLAG[@]}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_FLAGS="-include sys/resource.h" \
        -DCMAKE_C_COMPILER="${HOST_CC}" \
        -DCMAKE_CXX_COMPILER="${HOST_CXX}" \
        -DLLVM_TARGETS_TO_BUILD="RISCV" \
        -DLLVM_ENABLE_THREADS=OFF \
        -DLLVM_ENABLE_ZLIB=OFF \
        -DLLVM_ENABLE_ZSTD=OFF \
        -DLLVM_ENABLE_LIBXML2=OFF \
        -DLLVM_ENABLE_TERMINFO=OFF \
        -DLLVM_ENABLE_LIBEDIT=OFF \
        -DLLVM_INCLUDE_BENCHMARKS=OFF \
        -DLLVM_INCLUDE_TESTS=OFF \
        -DLLVM_INCLUDE_EXAMPLES=OFF \
        -DLLVM_INCLUDE_DOCS=OFF
    "${NINJA_BIN}" -C "${NATIVE_BUILD}" -j "${JOBS}" llvm-tblgen
fi

# 3. Cross-compile minimal single-threaded LLVM core libraries for vOS
echo "==> Configuring cross-compiled LLVM core libraries for vOS ${VOS_ARCH}"
"${CMAKE_BIN}" -G Ninja -S "${LLVM_REPO}/llvm" -B "${TARGET_BUILD}" \
    -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DLLVM_TABLEGEN="${TBLGEN_BIN}" \
    -DLLVM_HOST_TRIPLE="${VOS_TRIPLE}" \
    -DLLVM_DEFAULT_TARGET_TRIPLE="${VOS_TRIPLE}" \
    -DLLVM_TARGETS_TO_BUILD="${VOS_LLVM_TARGET}" \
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
    -DLLVM_BUILD_TOOLS=OFF \
    -DLLVM_BUILD_UTILS=OFF \
    -DLLVM_BUILD_RUNTIMES=OFF \
    -DHAVE_POSIX_REGEX=1 \
    -DHAVE_STEADY_CLOCK=1 \
    -DHAVE_BACKTRACE=0 \
    -DHAVE_DLOPEN=0 \
    -DHAVE_MALLINFO=0 \
    -DHAVE_MALLINFO2=0

echo "==> Building ${VOS_ARCH} LLVM core libraries (LLVMBitWriter, LLVMCore, LLVMTargetParser, LLVMSupport)"
"${NINJA_BIN}" -C "${TARGET_BUILD}" -j "${JOBS}" \
    LLVMBitWriter LLVMCore LLVMRemarks LLVMBitstreamReader LLVMBinaryFormat LLVMTargetParser LLVMSupport LLVMDemangle

# 4. Stage headers and static libraries into sysroot/usr/llvm
echo "==> Installing ${VOS_ARCH} LLVM headers and static libraries into ${LLVM_PREFIX}"
rm -rf "${LLVM_PREFIX}/include" "${LLVM_PREFIX}/lib"
mkdir -p "${LLVM_PREFIX}/include" "${LLVM_PREFIX}/lib"
cp -R "${LLVM_REPO}/llvm/include/." "${LLVM_PREFIX}/include/"
cp -R "${TARGET_BUILD}/include/." "${LLVM_PREFIX}/include/"
cp "${TARGET_BUILD}/lib"/libLLVM*.a "${LLVM_PREFIX}/lib/"

echo "==> Built ${VOS_ARCH} LLVM libraries:"
ls -lh "${LLVM_PREFIX}/lib"/libLLVM*.a
