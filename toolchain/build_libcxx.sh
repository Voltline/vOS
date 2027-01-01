#!/bin/bash
# FILE: toolchain/build_libcxx.sh
# Cross-compile LLVM libunwind, libc++abi, and libc++ (musl, VOS_ARCH: riscv64 or aarch64)
# into the vOS sysroot's usr/{include/c++/v1,lib}.

set -euo pipefail

LLVM_TAG="llvmorg-19.1.7"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
RT_REPO="${WORK_DIR}/llvm-runtimes"
OBJ_DIR="${WORK_DIR}/libcxx-obj"
[ "${VOS_ARCH}" = riscv64 ] || OBJ_DIR="${WORK_DIR}/libcxx-obj-${VOS_TAG}"
# LIBCXX_PIC=DIR builds position-independent archives into DIR instead, for the shared C++
# library (toolchain/build_shared_libs.sh), and leaves the sysroot alone.
if [ -n "${LIBCXX_PIC:-}" ]; then
    OBJ_DIR="${WORK_DIR}/libcxx-pic-obj"
    [ "${VOS_ARCH}" = riscv64 ] || OBJ_DIR="${WORK_DIR}/libcxx-pic-obj-${VOS_TAG}"
fi
SYSROOT="${VOS_SYSROOT}"
SYSROOT_INC="${SYSROOT}/usr/include"
SYSROOT_CXX_INC="${SYSROOT_INC}/c++/v1"
SYSROOT_LIB="${SYSROOT}/usr/lib"

if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
else
    LLVM_BIN="$(dirname "$(command -v clang)")"
fi

if [ -x /Library/Developer/CommandLineTools/usr/bin/git ]; then
    GIT_BIN="/Library/Developer/CommandLineTools/usr/bin/git"
else
    GIT_BIN="git"
fi

CC="${LLVM_BIN}/clang"
CXX="${LLVM_BIN}/clang++"
AR="${LLVM_BIN}/llvm-ar"
JOBS="${JOBS:-8}"

mkdir -p "${WORK_DIR}" "${OBJ_DIR}/unwind" "${OBJ_DIR}/cxxabi" "${OBJ_DIR}/cxx" \
         "${SYSROOT_CXX_INC}" "${SYSROOT_LIB}"

if [ ! -d "${RT_REPO}/libcxx" ]; then
    echo "==> Sparse-cloning libunwind, libcxxabi, libcxx (${LLVM_TAG})"
    rm -rf "${RT_REPO}"
    "${GIT_BIN}" clone --depth 1 --filter=blob:none --sparse --branch "${LLVM_TAG}" \
        "$(vos_mirror_url https://github.com/llvm/llvm-project.git)" "${RT_REPO}"
    "${GIT_BIN}" -C "${RT_REPO}" sparse-checkout set libunwind libcxxabi libcxx
fi

# 1. Install C++ & ABI headers into sysroot/usr/include/c++/v1
if [ -z "${LIBCXX_PIC:-}" ]; then
echo "==> Installing libc++, libc++abi, and libunwind headers into ${SYSROOT_CXX_INC}"
mkdir -p "${SYSROOT_INC}/linux"
cat > "${SYSROOT_INC}/linux/futex.h" <<'EOF'
#ifndef _LINUX_FUTEX_H
#define _LINUX_FUTEX_H
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_WAIT_PRIVATE (FUTEX_WAIT | FUTEX_PRIVATE_FLAG)
#define FUTEX_WAKE_PRIVATE (FUTEX_WAKE | FUTEX_PRIVATE_FLAG)
#endif
EOF
rm -rf "${SYSROOT_CXX_INC}"
mkdir -p "${SYSROOT_CXX_INC}"
cp -R "${RT_REPO}/libcxx/include/." "${SYSROOT_CXX_INC}/"
cp -R "${RT_REPO}/libcxxabi/include/." "${SYSROOT_CXX_INC}/"
cp -R "${RT_REPO}/libunwind/include/." "${SYSROOT_CXX_INC}/"
cp "${RT_REPO}/libcxx/vendor/llvm/default_assertion_handler.in" "${SYSROOT_CXX_INC}/__assertion_handler"
rm -f "${SYSROOT_CXX_INC}/CMakeLists.txt" "${SYSROOT_CXX_INC}/__config_site.in"

cat > "${SYSROOT_CXX_INC}/__config_site" <<'EOF'
#ifndef _LIBCPP___CONFIG_SITE
#define _LIBCPP___CONFIG_SITE

#define _LIBCPP_ABI_VERSION 1
#define _LIBCPP_ABI_NAMESPACE __1
#define _LIBCPP_HAS_THREAD_API_PTHREAD
#define _LIBCPP_HAS_MUSL_LIBC
#define _LIBCPP_HAS_NO_VENDOR_AVAILABILITY_ANNOTATIONS
#define _LIBCPP_HAS_NO_TIME_ZONE_DATABASE
#define _LIBCPP_HAS_NO_STD_MODULES
#define _LIBCPP_PSTL_BACKEND_SERIAL
#define _LIBCPP_HARDENING_MODE_DEFAULT _LIBCPP_HARDENING_MODE_NONE

#endif // _LIBCPP___CONFIG_SITE
EOF
fi

TARGET_FLAGS=(
    "${VOS_TARGET_FLAGS[@]}"
    -O2 -fno-stack-protector -ffunction-sections -fdata-sections -Qunused-arguments
    -nostdinc -nostdinc++
    -isystem "${SYSROOT_CXX_INC}"
    -isystem "${SYSROOT_INC}"
)
if [ -n "${LIBCXX_PIC:-}" ]; then
    TARGET_FLAGS+=(-fPIC)
    SYSROOT_LIB="${LIBCXX_PIC}"
    mkdir -p "${SYSROOT_LIB}"
fi

# 2. Build libunwind.a
echo "==> Building libunwind.a (${VOS_ARCH})"
UNWIND_DIR="${RT_REPO}/libunwind/src"
UNWIND_DEFS=(
    -D_LIBUNWIND_IS_NATIVE_ONLY
    -D_LIBUNWIND_USE_DLADDR=0
    -I"${RT_REPO}/libunwind/include"
    -I"${UNWIND_DIR}"
)

UNWIND_OBJS=()
for src in libunwind.cpp; do
    obj="${OBJ_DIR}/unwind/${src%.cpp}.o"
    "${CXX}" "${TARGET_FLAGS[@]}" -std=c++17 -fno-exceptions -fno-rtti \
        "${UNWIND_DEFS[@]}" -c "${UNWIND_DIR}/${src}" -o "${obj}"
    UNWIND_OBJS+=("${obj}")
done
for src in UnwindLevel1.c UnwindLevel1-gcc-ext.c; do
    obj="${OBJ_DIR}/unwind/${src%.c}.o"
    "${CC}" "${TARGET_FLAGS[@]}" -std=c11 -fno-exceptions \
        "${UNWIND_DEFS[@]}" -c "${UNWIND_DIR}/${src}" -o "${obj}"
    UNWIND_OBJS+=("${obj}")
done
for src in UnwindRegistersRestore.S UnwindRegistersSave.S; do
    obj="${OBJ_DIR}/unwind/${src%.S}.o"
    "${CC}" "${TARGET_FLAGS[@]}" "${UNWIND_DEFS[@]}" -c "${UNWIND_DIR}/${src}" -o "${obj}"
    UNWIND_OBJS+=("${obj}")
done
rm -f "${SYSROOT_LIB}/libunwind.a"
"${AR}" rcs "${SYSROOT_LIB}/libunwind.a" "${UNWIND_OBJS[@]}"

# 3. Build libc++abi.a, with threads: function-local statics are guarded by a futex (two threads
# entering one at once wait, not abort), exception globals are per thread, and libunwind's FDE
# cache has a real lock
echo "==> Building libc++abi.a (${VOS_ARCH})"
CXXABI_DIR="${RT_REPO}/libcxxabi/src"
CXXABI_SRCS=(
    abort_message.cpp
    cxa_aux_runtime.cpp
    cxa_default_handlers.cpp
    cxa_demangle.cpp
    cxa_exception.cpp
    cxa_exception_storage.cpp
    cxa_guard.cpp
    cxa_handlers.cpp
    cxa_personality.cpp
    cxa_thread_atexit.cpp
    cxa_vector.cpp
    cxa_virtual.cpp
    fallback_malloc.cpp
    private_typeinfo.cpp
    stdlib_exception.cpp
    stdlib_new_delete.cpp
    stdlib_stdexcept.cpp
    stdlib_typeinfo.cpp
)
CXXABI_FLAGS=(
    "${TARGET_FLAGS[@]}"
    -std=c++20 -funwind-tables -fstrict-aliasing
    -D_LIBCXXABI_BUILDING_LIBRARY
    -DLIBCXXABI_USE_LLVM_UNWINDER
    -D_LIBCPP_ENABLE_CXX17_REMOVED_UNEXPECTED_FUNCTIONS
    -I"${RT_REPO}/libcxxabi/include"
    -I"${RT_REPO}/libcxx/src"
    -I"${CXXABI_DIR}"
)

CXXABI_OBJS=()
PIDS=()
for src in "${CXXABI_SRCS[@]}"; do
    obj="${OBJ_DIR}/cxxabi/${src%.cpp}.o"
    CXXABI_OBJS+=("${obj}")
    "${CXX}" "${CXXABI_FLAGS[@]}" -c "${CXXABI_DIR}/${src}" -o "${obj}" &
    PIDS+=($!)
    if [ "${#PIDS[@]}" -ge "${JOBS}" ]; then
        wait "${PIDS[0]}"
        PIDS=("${PIDS[@]:1}")
    fi
done
for pid in "${PIDS[@]}"; do
    wait "${pid}"
done
rm -f "${SYSROOT_LIB}/libc++abi.a"
"${AR}" rcs "${SYSROOT_LIB}/libc++abi.a" "${CXXABI_OBJS[@]}"

# 4. Build libc++.a
echo "==> Building libc++.a (${VOS_ARCH})"
CXX_DIR="${RT_REPO}/libcxx/src"
CXX_SRCS=(
    algorithm.cpp
    any.cpp
    atomic.cpp
    barrier.cpp
    bind.cpp
    call_once.cpp
    charconv.cpp
    chrono.cpp
    condition_variable.cpp
    condition_variable_destructor.cpp
    error_category.cpp
    exception.cpp
    expected.cpp
    filesystem/directory_entry.cpp
    filesystem/directory_iterator.cpp
    filesystem/filesystem_clock.cpp
    filesystem/filesystem_error.cpp
    filesystem/operations.cpp
    filesystem/path.cpp
    fstream.cpp
    functional.cpp
    future.cpp
    hash.cpp
    ios.cpp
    ios.instantiations.cpp
    iostream.cpp
    legacy_pointer_safety.cpp
    locale.cpp
    memory.cpp
    memory_resource.cpp
    mutex.cpp
    mutex_destructor.cpp
    new.cpp
    new_handler.cpp
    new_helpers.cpp
    optional.cpp
    ostream.cpp
    print.cpp
    random.cpp
    random_shuffle.cpp
    regex.cpp
    ryu/d2fixed.cpp
    ryu/d2s.cpp
    ryu/f2s.cpp
    shared_mutex.cpp
    stdexcept.cpp
    string.cpp
    strstream.cpp
    system_error.cpp
    thread.cpp
    typeinfo.cpp
    valarray.cpp
    variant.cpp
    vector.cpp
    verbose_abort.cpp
)
CXX_FLAGS=(
    "${TARGET_FLAGS[@]}"
    -std=c++23 -funwind-tables -fstrict-aliasing
    -D_LIBCPP_BUILDING_LIBRARY
    -DLIBCXX_BUILDING_LIBCXXABI
    -D_LIBCPP_REMOVE_TRANSITIVE_INCLUDES
    -I"${CXX_DIR}"
)

CXX_OBJS=()
PIDS=()
for src in "${CXX_SRCS[@]}"; do
    obj="${OBJ_DIR}/cxx/$(echo "${src%.cpp}" | tr '/' '_').o"
    CXX_OBJS+=("${obj}")
    "${CXX}" "${CXX_FLAGS[@]}" -c "${CXX_DIR}/${src}" -o "${obj}" &
    PIDS+=($!)
    if [ "${#PIDS[@]}" -ge "${JOBS}" ]; then
        wait "${PIDS[0]}"
        PIDS=("${PIDS[@]:1}")
    fi
done
for pid in "${PIDS[@]}"; do
    wait "${pid}"
done
rm -f "${SYSROOT_LIB}/libc++.a"
"${AR}" rcs "${SYSROOT_LIB}/libc++.a" "${CXX_OBJS[@]}"

echo "==> Built C++ runtime stack in ${SYSROOT_LIB}:"
ls -lh "${SYSROOT_LIB}/libunwind.a" "${SYSROOT_LIB}/libc++abi.a" "${SYSROOT_LIB}/libc++.a"
