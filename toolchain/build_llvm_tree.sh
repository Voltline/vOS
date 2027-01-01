#!/bin/bash
# FILE: toolchain/build_llvm_tree.sh
# Cross-compile LLVM 19.1.7 for vOS (VOS_ARCH) in one build tree, so its libraries are compiled
# once for all of what runs on vOS:
#   - llc and ld.lld, which the native vlangc runs (<out>/user_llc.elf, <out>/user_lld.elf);
#   - LLVM's headers and the static libraries the native vlangc links (<sysroot>/usr/llvm);
#   - clang and clang++, laid out with what they need to compile and link C and C++ in
#     <out>/clang-root, which the disk image takes as /usr: bin/clang with the clang++, cc, and c++
#     names and the configuration files, POSIX's ar, nm, and strip (llvm-ar, llvm-nm, and
#     llvm-objcopy, which also answer to ranlib and objcopy), the compiler's own headers and builtins in
#     lib/clang/19, and the libc++ libraries. The disk image adds the headers of musl and libc++
#     and musl's libraries from the sysroot.
# Everything is single-threaded (vOS runs each as one process) and has only the architecture's
# own back end.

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
LLVM_PREFIX="${SYSROOT_USR}/llvm"
OUT_LLC="${VOS_OUT}/user_llc.elf"
OUT_LLD="${VOS_OUT}/user_lld.elf"
OUT_ROOT="${VOS_OUT}/clang-root"
TRIPLE="${VOS_TRIPLE}"
# The libraries the native vlangc links (toolchain/build_vlangc_target.sh)
VLANGC_LIBS=(TransformUtils BitWriter Analysis Object MCParser MC BitReader ProfileData Core Remarks
             BitstreamReader BinaryFormat TargetParser Support Demangle)

if [ -x /Library/Developer/CommandLineTools/usr/bin/git ]; then
    GIT_BIN="/Library/Developer/CommandLineTools/usr/bin/git"
else
    GIT_BIN="git"
fi
HOST_CC="${VOS_LLVM_BIN}/clang"
HOST_CXX="${VOS_LLVM_BIN}/clang++"
CMAKE_BIN="$(command -v cmake || echo /opt/homebrew/bin/cmake)"
NINJA_BIN="$(command -v ninja || echo /opt/homebrew/bin/ninja)"
STRIP_BIN="${VOS_STRIP}"
JOBS="${JOBS:-8}"

mkdir -p "${WORK_DIR}"

# 1. llvm, lld, clang, and cmake from the sparse checkout of the tag
if [ ! -d "${LLVM_REPO}/.git" ]; then
    echo "==> Sparse-cloning ${LLVM_TAG}"
    rm -rf "${LLVM_REPO}"
    "${GIT_BIN}" clone --depth 1 --filter=blob:none --sparse --branch "${LLVM_TAG}" \
        "$(vos_mirror_url https://github.com/llvm/llvm-project.git)" "${LLVM_REPO}"
fi
for dir in llvm cmake lld clang; do
    if [ ! -d "${LLVM_REPO}/${dir}" ]; then
        echo "==> Extending the sparse checkout of ${LLVM_TAG} with ${dir}"
        "${GIT_BIN}" -C "${LLVM_REPO}" sparse-checkout add "${dir}"
    fi
done

# 2. Host llvm-tblgen and clang-tblgen of the same version
HOST_SYSROOT_FLAG=()
if [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk ]; then
    HOST_SYSROOT_FLAG=(-DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk)
fi
TBLGEN_BIN="${NATIVE_BUILD}/bin/llvm-tblgen"
CLANG_TBLGEN="${NATIVE_BUILD}/bin/clang-tblgen"
if [ ! -x "${TBLGEN_BIN}" ] || [ ! -x "${CLANG_TBLGEN}" ]; then
    echo "==> Building host llvm-tblgen and clang-tblgen (${LLVM_TAG})"
    "${CMAKE_BIN}" -G Ninja -S "${LLVM_REPO}/llvm" -B "${NATIVE_BUILD}" \
        "${HOST_SYSROOT_FLAG[@]}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_FLAGS="-include sys/resource.h" \
        -DCMAKE_C_COMPILER="${HOST_CC}" \
        -DCMAKE_CXX_COMPILER="${HOST_CXX}" \
        -DLLVM_ENABLE_PROJECTS=clang \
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
    "${NINJA_BIN}" -C "${NATIVE_BUILD}" -j "${JOBS}" llvm-tblgen clang-tblgen
fi

# 3. The cross build
echo "==> Configuring the ${VOS_ARCH} LLVM tree (llc, lld, clang: -O2, ThinLTO, mimalloc)"
"${CMAKE_BIN}" -G Ninja -S "${LLVM_REPO}/llvm" -B "${TARGET_BUILD}" \
    -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS_RELEASE="-O2 -DNDEBUG" \
    -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" \
    -DLLVM_ENABLE_LTO=Thin \
    -DCMAKE_EXE_LINKER_FLAGS="${SYSROOT_USR}/lib/mimalloc.o" \
    -DLLVM_TABLEGEN="${TBLGEN_BIN}" \
    -DCLANG_TABLEGEN="${CLANG_TBLGEN}" \
    -DLLVM_HOST_TRIPLE="${TRIPLE}" \
    -DLLVM_DEFAULT_TARGET_TRIPLE="${TRIPLE}" \
    -DLLVM_TARGETS_TO_BUILD="${VOS_LLVM_TARGET}" \
    -DLLVM_ENABLE_PROJECTS="clang;lld" \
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

echo "==> Building ${VOS_ARCH} llc, lld, clang, ar, nm, strip, and vlangc's LLVM libraries"
"${NINJA_BIN}" -C "${TARGET_BUILD}" -j "${JOBS}" llc lld clang clang-resource-headers \
    llvm-ar llvm-nm llvm-objcopy "${VLANGC_LIBS[@]/#/LLVM}"

# 4. llc and ld.lld
mkdir -p "$(dirname "${OUT_LLC}")"
cp "${TARGET_BUILD}/bin/llc" "${OUT_LLC}"
cp "${TARGET_BUILD}/bin/lld" "${OUT_LLD}"
"${STRIP_BIN}" --strip-debug "${OUT_LLC}" "${OUT_LLD}"

# 5. LLVM's headers and libraries for the native vlangc
rm -rf "${LLVM_PREFIX}"
mkdir -p "${LLVM_PREFIX}/include" "${LLVM_PREFIX}/lib"
cp -R "${LLVM_REPO}/llvm/include/." "${LLVM_PREFIX}/include/"
cp -R "${TARGET_BUILD}/include/." "${LLVM_PREFIX}/include/"
for lib in "${VLANGC_LIBS[@]}"; do
    cp "${TARGET_BUILD}/lib/libLLVM${lib}.a" "${LLVM_PREFIX}/lib/"
done

# 6. The tree for /usr
rm -rf "${OUT_ROOT}"
RES="${OUT_ROOT}/lib/clang/${LLVM_MAJOR}"
mkdir -p "${OUT_ROOT}/bin" "${OUT_ROOT}/lib" "${RES}/lib/${TRIPLE}"
cp "${TARGET_BUILD}/bin/clang-${LLVM_MAJOR}" "${OUT_ROOT}/bin/clang"
"${STRIP_BIN}" "${OUT_ROOT}/bin/clang"
# POSIX's ar, nm, and strip; llvm-ar is also ranlib, and llvm-objcopy is strip or objcopy by its
# name (the disk image adds ranlib and objcopy as links)
cp "${TARGET_BUILD}/bin/llvm-ar" "${OUT_ROOT}/bin/ar"
cp "${TARGET_BUILD}/bin/llvm-nm" "${OUT_ROOT}/bin/nm"
cp "${TARGET_BUILD}/bin/llvm-objcopy" "${OUT_ROOT}/bin/strip"
"${STRIP_BIN}" "${OUT_ROOT}/bin/ar" "${OUT_ROOT}/bin/nm" "${OUT_ROOT}/bin/strip"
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
printf '%s\n' '# vOS: dynamic linking by default; pass -static for a static program' > "${OUT_ROOT}/bin/${TRIPLE}-clang.cfg"
for drv in clang++ c++; do
    printf '%s\n%s\n' \
        '# vOS: dynamic linking by default; pass -static for a static program' \
        '-fpch-validate-input-files-content' \
        > "${OUT_ROOT}/bin/${TRIPLE}-${drv}.cfg"
done
# clang++ links -lc++ only, so libc++.a is a linker script that adds libc++abi.
cp "${SYSROOT_USR}/lib/libc++.a" "${OUT_ROOT}/lib/libc++_static.a"
cp "${SYSROOT_USR}/lib/libc++abi.a" "${SYSROOT_USR}/lib/libunwind.a" "${OUT_ROOT}/lib/"
# musl keeps everything in libc.a; these empty archives let -lm, -lpthread, and the like link.
for lib in m pthread rt dl util crypt resolv xnet; do
    cp "${SYSROOT_USR}/lib/lib${lib}.a" "${OUT_ROOT}/lib/"
done
echo 'GROUP(libc++_static.a libc++abi.a)' > "${OUT_ROOT}/lib/libc++.a"

echo "==> LLVM for vOS ${VOS_ARCH}:"
ls -lh "${OUT_LLC}" "${OUT_LLD}" "${OUT_ROOT}/bin/clang" "${OUT_ROOT}/bin/ar" "${OUT_ROOT}/bin/nm" "${OUT_ROOT}/bin/strip"
