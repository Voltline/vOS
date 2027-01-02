#!/bin/bash
# FILE: toolchain/build_vlangc_target.sh
# Cross-compile a native vlangc for vOS (VOS_ARCH) with vos-cxx and the LLVM 19.1.7 core libraries
# built for vOS

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
VLANG_DIR="${VLANG_DIR:-${ROOT_DIR}/../vLang}"
LLVM_PREFIX="${VOS_SYSROOT}/usr/llvm"
OBJ_DIR="${ROOT_DIR}/build/third_party/vlangc-${VOS_TAG}-obj"
OUT_ELF="${1:-${VOS_OUT}/user_vlangc.elf}"
VOS_CXX="${ROOT_DIR}/toolchain/vos-cxx"
JOBS="${JOBS:-8}"

if [ ! -d "${VLANG_DIR}/src" ]; then
    echo "Error: vLang source directory not found at ${VLANG_DIR}" >&2
    exit 1
fi

if [ ! -f "${LLVM_PREFIX}/lib/libLLVMCore.a" ]; then
    "${ROOT_DIR}/toolchain/build_llvm_tree.sh"
fi

# Ensure flex/bison generated parser.tab.cpp, parser.tab.hpp, lexer.cpp are up to date
if [ ! -f "${VLANG_DIR}/parser.tab.cpp" ] || [ ! -f "${VLANG_DIR}/lexer.cpp" ] || \
   [ "${VLANG_DIR}/src/parser.y" -nt "${VLANG_DIR}/parser.tab.cpp" ] || \
   [ "${VLANG_DIR}/src/lexer.l" -nt "${VLANG_DIR}/lexer.cpp" ]; then
    echo "==> Generating lexer.cpp and parser.tab.cpp in ${VLANG_DIR}"
    if [ -x /Library/Developer/CommandLineTools/usr/bin/make ]; then
        DEVELOPER_DIR=/Library/Developer/CommandLineTools \
            /Library/Developer/CommandLineTools/usr/bin/make -C "${VLANG_DIR}" parser.tab.hpp lexer.cpp
    else
        make -C "${VLANG_DIR}" parser.tab.hpp lexer.cpp
    fi
fi

mkdir -p "${OBJ_DIR}" "$(dirname "${OUT_ELF}")"

SRCS=(lexer.cpp parser.tab.cpp)
for f in "${VLANG_DIR}"/src/*.cpp; do
    base="$(basename "${f}")"
    case "${base}" in
        vlangfmt.cpp|vlang_lsp.cpp|vlang-lsp.cpp) continue ;;
    esac
    SRCS+=("src/${base}")
done

CXXFLAGS=(
    -std=c++20 -Os
    -fno-exceptions
    -DVOS_NATIVE_DRIVER
    -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS
    -I"${LLVM_PREFIX}/include"
    -I"${VLANG_DIR}/include"
    -I"${VLANG_DIR}"
)

echo "==> Cross-compiling ${#SRCS[@]} vlangc translation units for vOS ${VOS_ARCH}"
OBJS=()
PIDS=()
for src in "${SRCS[@]}"; do
    obj="${OBJ_DIR}/$(basename "${src%.cpp}").o"
    OBJS+=("${obj}")
    extra=()
    # llvm_clone.cpp instantiates llvm::ValueMap, whose CallbackVH needs typeinfo that an LLVM built
    # without RTTI does not have; it uses no RTTI itself
    [ "$(basename "${src}")" = llvm_clone.cpp ] && extra=(-fno-rtti)
    "${VOS_CXX}" "${CXXFLAGS[@]}" ${extra[@]+"${extra[@]}"} -c "${VLANG_DIR}/${src}" -o "${obj}" &
    PIDS+=($!)
    if [ "${#PIDS[@]}" -ge "${JOBS}" ]; then
        wait "${PIDS[0]}"
        PIDS=("${PIDS[@]:1}")
    fi
done
for pid in "${PIDS[@]}"; do
    wait "${pid}"
done

echo "==> Linking native ${VOS_ARCH} vlangc -> ${OUT_ELF}"
"${VOS_CXX}" -Os -Wl,--gc-sections \
    "${OBJS[@]}" \
    -Wl,--start-group \
    "${LLVM_PREFIX}/lib/libLLVMTransformUtils.a" \
    "${LLVM_PREFIX}/lib/libLLVMBitWriter.a" \
    "${LLVM_PREFIX}/lib/libLLVMAnalysis.a" \
    "${LLVM_PREFIX}/lib/libLLVMObject.a" \
    "${LLVM_PREFIX}/lib/libLLVMMCParser.a" \
    "${LLVM_PREFIX}/lib/libLLVMMC.a" \
    "${LLVM_PREFIX}/lib/libLLVMBitReader.a" \
    "${LLVM_PREFIX}/lib/libLLVMProfileData.a" \
    "${LLVM_PREFIX}/lib/libLLVMCore.a" \
    "${LLVM_PREFIX}/lib/libLLVMRemarks.a" \
    "${LLVM_PREFIX}/lib/libLLVMBitstreamReader.a" \
    "${LLVM_PREFIX}/lib/libLLVMBinaryFormat.a" \
    "${LLVM_PREFIX}/lib/libLLVMTargetParser.a" \
    "${LLVM_PREFIX}/lib/libLLVMSupport.a" \
    "${LLVM_PREFIX}/lib/libLLVMDemangle.a" \
    -Wl,--end-group \
    -o "${OUT_ELF}"

if [ -n "${VOS_STRIP}" ] && [ -x "${VOS_STRIP}" ]; then
    "${VOS_STRIP}" --strip-debug "${OUT_ELF}"
fi

echo "==> Built native ${VOS_ARCH} vlangc:"
ls -lh "${OUT_ELF}"
