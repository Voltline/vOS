#!/bin/bash
# FILE: toolchain/build_clang_target.sh
# Cross-compile a single-threaded clang (with the VOS_ARCH back end only) that runs on vOS, and lay
# out what it needs to compile and link C and C++ there in <out>/clang-root, which the disk image
# takes as /usr: bin/clang with the clang++, cc, and c++ names and the configuration files, the
# compiler's own headers and builtins in lib/clang/19, and the libc++ libraries. The disk image
# adds the headers of musl and libc++ and musl's libraries from the sysroot.

set -euo pipefail

LLVM_TAG="llvmorg-19.1.7"
LLVM_MAJOR=19
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
LLVM_REPO="${WORK_DIR}/llvm-runtimes"
NATIVE_BUILD="${WORK_DIR}/llvm-native-tblgen"
TARGET_BUILD="${WORK_DIR}/llvm-${VOS_TAG}-clang-build"
SYSROOT_USR="${VOS_SYSROOT}/usr"
OUT_ROOT="${VOS_OUT}/clang-root"
TRIPLE="${VOS_TRIPLE}"

if [ -x /Library/Developer/CommandLineTools/usr/bin/git ]; then
    GIT_BIN="/Library/Developer/CommandLineTools/usr/bin/git"
else
    GIT_BIN="git"
fi
CMAKE_BIN="$(command -v cmake || echo /opt/homebrew/bin/cmake)"
NINJA_BIN="$(command -v ninja || echo /opt/homebrew/bin/ninja)"
STRIP_BIN="/opt/homebrew/opt/llvm/bin/llvm-strip"
JOBS="${JOBS:-8}"

# 1. The clang sources, next to llvm and lld in the sparse checkout
if [ ! -d "${LLVM_REPO}/clang" ]; then
    echo "==> Extending sparse checkout of ${LLVM_TAG} with clang"
    "${GIT_BIN}" -C "${LLVM_REPO}" sparse-checkout add clang
fi
if [ ! -x "${NATIVE_BUILD}/bin/llvm-tblgen" ]; then
    "${ROOT_DIR}/toolchain/build_llvm_target.sh"
fi

# 2. A host clang-tblgen of the same version
CLANG_TBLGEN="${NATIVE_BUILD}/bin/clang-tblgen"
if [ ! -x "${CLANG_TBLGEN}" ]; then
    echo "==> Building host clang-tblgen"
    "${CMAKE_BIN}" "${NATIVE_BUILD}" -DLLVM_ENABLE_PROJECTS=clang
    "${NINJA_BIN}" -C "${NATIVE_BUILD}" -j "${JOBS}" clang-tblgen
fi

# 3. clang for vOS. Threads are off: vOS runs it as one process, and the compiler runs in the
# driver's process.
echo "==> Configuring ${VOS_ARCH} clang cross-build"
"${CMAKE_BIN}" -G Ninja -S "${LLVM_REPO}/llvm" -B "${TARGET_BUILD}" \
    -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DLLVM_TABLEGEN="${NATIVE_BUILD}/bin/llvm-tblgen" \
    -DCLANG_TABLEGEN="${CLANG_TBLGEN}" \
    -DLLVM_HOST_TRIPLE="${TRIPLE}" \
    -DLLVM_DEFAULT_TARGET_TRIPLE="${TRIPLE}" \
    -DLLVM_TARGETS_TO_BUILD="${VOS_LLVM_TARGET}" \
    -DLLVM_ENABLE_PROJECTS="clang" \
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
    -DLLVM_BUILD_UTILS=OFF \
    -DLLVM_BUILD_RUNTIMES=OFF \
    -DCLANG_DEFAULT_LINKER=lld \
    -DCLANG_DEFAULT_RTLIB=compiler-rt \
    -DCLANG_DEFAULT_UNWINDLIB=libunwind \
    -DCLANG_DEFAULT_CXX_STDLIB=libc++ \
    -DCLANG_ENABLE_ARCMT=OFF \
    -DCLANG_ENABLE_STATIC_ANALYZER=OFF \
    -DCLANG_ENABLE_OBJC_REWRITER=OFF \
    -DCLANG_PLUGIN_SUPPORT=OFF \
    -DCLANG_BUILD_TOOLS=OFF \
    -DCLANG_INCLUDE_TESTS=OFF \
    -DCLANG_INCLUDE_DOCS=OFF \
    -DHAVE_POSIX_REGEX=1 \
    -DHAVE_STEADY_CLOCK=1 \
    -DHAVE_BACKTRACE=0 \
    -DHAVE_DLOPEN=0 \
    -DHAVE_MALLINFO=0 \
    -DHAVE_MALLINFO2=0

echo "==> Building ${VOS_ARCH} clang"
"${NINJA_BIN}" -C "${TARGET_BUILD}" -j "${JOBS}" clang clang-resource-headers

# 4. The tree for /usr
rm -rf "${OUT_ROOT}"
RES="${OUT_ROOT}/lib/clang/${LLVM_MAJOR}"
mkdir -p "${OUT_ROOT}/bin" "${OUT_ROOT}/lib" "${RES}/lib/${TRIPLE}"
cp "${TARGET_BUILD}/bin/clang-${LLVM_MAJOR}" "${OUT_ROOT}/bin/clang"
"${STRIP_BIN}" "${OUT_ROOT}/bin/clang"
cp -R "${TARGET_BUILD}/lib/clang/${LLVM_MAJOR}/include" "${RES}/include"
cp "${SYSROOT_USR}/lib/libclang_rt.builtins.a" "${RES}/lib/${TRIPLE}/libclang_rt.builtins.a"
# Without these, the driver asks for GCC's crtbeginT.o and crtend.o.
CRT_SRC="${WORK_DIR}/llvm-compiler-rt/compiler-rt/lib/builtins"
for part in crtbegin crtend; do
    "${ROOT_DIR}/toolchain/vos-cc" -c -O2 -fno-lto -fPIC -DCRT_HAS_INITFINI_ARRAY -DEH_USE_FRAME_REGISTRY=0 \
        "${CRT_SRC}/${part}.c" -o "${RES}/lib/${TRIPLE}/clang_rt.${part}.o"
done
# Programs link dynamically against /usr/lib/libc.so (the dynamic linker) like on Linux; -static
# still gives a static one.
for drv in clang clang++; do
    printf '%s\n' '# vOS: dynamic linking by default; pass -static for a static program' > "${OUT_ROOT}/bin/${TRIPLE}-${drv}.cfg"
done
# clang++ links -lc++ only, so libc++.a is a linker script that adds libc++abi.
cp "${SYSROOT_USR}/lib/libc++.a" "${OUT_ROOT}/lib/libc++_static.a"
cp "${SYSROOT_USR}/lib/libc++abi.a" "${SYSROOT_USR}/lib/libunwind.a" "${OUT_ROOT}/lib/"
# musl keeps everything in libc.a; these empty archives let -lm, -lpthread, and the like link.
for lib in m pthread rt dl util crypt resolv xnet; do
    cp "${SYSROOT_USR}/lib/lib${lib}.a" "${OUT_ROOT}/lib/"
done
echo 'GROUP(libc++_static.a libc++abi.a)' > "${OUT_ROOT}/lib/libc++.a"
echo "==> clang for vOS: $(du -sh "${OUT_ROOT}/bin/clang" | cut -f1) binary, $(du -sh "${OUT_ROOT}" | cut -f1) in all"
