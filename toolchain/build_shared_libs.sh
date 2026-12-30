#!/bin/bash
# FILE: toolchain/build_shared_libs.sh
# Build the shared libraries of vOS (VOS_ARCH) into <out>/shared-libs: musl's libc.so, which is
# also the dynamic linker /lib/ld-musl-<arch>.so.1, and libc++.so.1 with libc++abi and libunwind inside.
# The static libraries in the sysroot, which everything else links, are not touched.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
WORK_DIR="${ROOT_DIR}/build/third_party"
OUT="${VOS_OUT}/shared-libs"
SYSROOT_USR="${VOS_SYSROOT}/usr"
LLVM_BIN="${VOS_LLVM_BIN}"
LLD_BIN="${VOS_LLD}"
RESOURCE_INC="$("${LLVM_BIN}/clang" -print-resource-dir)/include"
BUILTINS="${SYSROOT_USR}/lib/libclang_rt.builtins.a"
TARGET=("${VOS_TARGET_FLAGS[@]}")
MUSL_SRC="${WORK_DIR}/musl-${VOS_MUSL_VERSION}"
MUSL_BUILD="${WORK_DIR}/musl-shared-build"
[ "${VOS_ARCH}" = riscv64 ] || MUSL_BUILD="${WORK_DIR}/musl-shared-build-${VOS_TAG}"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${OUT}" "${MUSL_BUILD}"

# The static builtins leave out complex multiplication, which libc.so must export for cpow().
EXTRA="${WORK_DIR}/shared-extra"
[ "${VOS_ARCH}" = riscv64 ] || EXTRA="${WORK_DIR}/shared-extra-${VOS_TAG}"
RT_SRC="${WORK_DIR}/llvm-compiler-rt/compiler-rt/lib/builtins"
mkdir -p "${EXTRA}"
for f in mulsc3 muldc3 multc3 divsc3 divdc3 divtc3; do
    [ -f "${EXTRA}/${f}.o" ] || "${LLVM_BIN}/clang" "${TARGET[@]}" --sysroot="${VOS_SYSROOT}" \
        -O2 -fPIC -ffreestanding -fno-stack-protector -nostdinc \
        -isystem "${SYSROOT_USR}/include" -idirafter "${RESOURCE_INC}" \
        -I"${RT_SRC}" -c "${RT_SRC}/${f}.c" -o "${EXTRA}/${f}.o"
done
"${VOS_AR}" rcs "${EXTRA}/libcomplex.a" "${EXTRA}"/*.o

# ===== musl libc.so ===== (again when the musl version or vOS's musl patches change)
MUSL_ID="$(vos_musl_id)"
if [ ! -f "${OUT}/libc.so" ] || [ "$(cat "${OUT}/.vos-musl-id" 2>/dev/null)" != "${MUSL_ID}" ]; then
    rm -rf "${MUSL_BUILD}"
    mkdir -p "${MUSL_BUILD}"
    (
        cd "${MUSL_BUILD}"
        [ -f config.mak ] || "${MUSL_SRC}/configure" --target="${VOS_ARCH}-linux-musl" --prefix=/usr \
            --enable-shared --disable-static \
            CC="${LLVM_BIN}/clang ${TARGET[*]} -fuse-ld=${LLD_BIN}" AR="${VOS_AR}" \
            RANLIB="${VOS_RANLIB}" CFLAGS="${VOS_MUSL_CFLAGS}" LIBCC="${EXTRA}/libcomplex.a ${BUILTINS}"
        make -j8 lib/libc.so
        cp lib/libc.so "${OUT}/libc.so"
    )
    printf '%s\n' "${MUSL_ID}" > "${OUT}/.vos-musl-id"
fi

# ===== libc++.so.1 ===== (again when build_libcxx.sh changes how the runtime is built)
if [ ! -f "${OUT}/libc++.so.1" ] || [ "${ROOT_DIR}/toolchain/build_libcxx.sh" -nt "${OUT}/libc++.so.1" ]; then
    PIC="${WORK_DIR}/libcxx-pic"
    [ "${VOS_ARCH}" = riscv64 ] || PIC="${WORK_DIR}/libcxx-pic-${VOS_TAG}"
    LIBCXX_PIC="${PIC}" "${ROOT_DIR}/toolchain/build_libcxx.sh"
    "${LLVM_BIN}/clang" "${TARGET[@]}" -fuse-ld="${LLD_BIN}" -nostdlib -shared -Wl,-soname,libc++.so.1 \
        -Wl,--whole-archive "${PIC}/libc++.a" "${PIC}/libc++abi.a" "${PIC}/libunwind.a" -Wl,--no-whole-archive \
        -L"${OUT}" -lc "${BUILTINS}" -o "${OUT}/libc++.so.1"
fi

"${VOS_STRIP}" --strip-unneeded "${OUT}/libc.so" "${OUT}/libc++.so.1"
ls -lh "${OUT}"
