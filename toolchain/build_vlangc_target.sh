#!/bin/bash
# FILE: toolchain/build_vlangc_target.sh
# Cross-compile native RV64 vlangc for vOS using vos-cxx and RV64 LLVM 19.1.7 core libraries

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
VLANG_DIR="${VLANG_DIR:-${ROOT_DIR}/../vLang}"
LLVM_PREFIX="${ROOT_DIR}/sysroot/usr/llvm"
OBJ_DIR="${ROOT_DIR}/build/third_party/vlangc-rv64-obj"
OUT_ELF="${1:-${ROOT_DIR}/build/user_vlangc.elf}"
VOS_CXX="${ROOT_DIR}/toolchain/vos-cxx"
JOBS="${JOBS:-8}"

if [ ! -d "${VLANG_DIR}/src" ]; then
    echo "Error: vLang source directory not found at ${VLANG_DIR}" >&2
    exit 1
fi

if [ ! -f "${LLVM_PREFIX}/lib/libLLVMCore.a" ]; then
    "${ROOT_DIR}/toolchain/build_llvm_target.sh"
fi

# Ensure flex/bison generated parser.tab.cpp, parser.tab.hpp, lexer.cpp exist
if [ ! -f "${VLANG_DIR}/parser.tab.cpp" ] || [ ! -f "${VLANG_DIR}/lexer.cpp" ]; then
    echo "==> Generating lexer.cpp and parser.tab.cpp in ${VLANG_DIR}"
    DEVELOPER_DIR=/Library/Developer/CommandLineTools \
        /Library/Developer/CommandLineTools/usr/bin/make -C "${VLANG_DIR}" parser.tab.hpp lexer.cpp
fi

mkdir -p "${OBJ_DIR}" "$(dirname "${OUT_ELF}")"

SRCS=(
    lexer.cpp
    parser.tab.cpp
    src/codegen_utils.cpp
    src/ast_node.cpp
    src/ast_class.cpp
    src/ast_func.cpp
    src/ast_stmt.cpp
    src/ast_expr.cpp
    src/ast_string.cpp
    src/ast_reflect.cpp
    src/ast_spawn.cpp
    src/symbol.cpp
    src/semanticAnalysis.cpp
    src/errorReporter.cpp
    src/main.cpp
)

CXXFLAGS=(
    -std=c++20 -Os
    -fno-exceptions
    -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS
    -I"${LLVM_PREFIX}/include"
    -I"${VLANG_DIR}/include"
    -I"${VLANG_DIR}"
)

echo "==> Cross-compiling ${#SRCS[@]} vlangc translation units for vOS RV64"
OBJS=()
PIDS=()
for src in "${SRCS[@]}"; do
    obj="${OBJ_DIR}/$(basename "${src%.cpp}").o"
    OBJS+=("${obj}")
    "${VOS_CXX}" "${CXXFLAGS[@]}" -c "${VLANG_DIR}/${src}" -o "${obj}" &
    PIDS+=($!)
    if [ "${#PIDS[@]}" -ge "${JOBS}" ]; then
        wait "${PIDS[0]}"
        PIDS=("${PIDS[@]:1}")
    fi
done
for pid in "${PIDS[@]}"; do
    wait "${pid}"
done

echo "==> Linking native RV64 vlangc -> ${OUT_ELF}"
"${VOS_CXX}" -Os -Wl,--gc-sections \
    "${OBJS[@]}" \
    -Wl,--start-group \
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

if [ -x /opt/homebrew/opt/llvm/bin/llvm-strip ]; then
    /opt/homebrew/opt/llvm/bin/llvm-strip --strip-debug "${OUT_ELF}"
fi

echo "==> Built native RV64 vlangc:"
ls -lh "${OUT_ELF}"
