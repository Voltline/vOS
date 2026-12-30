# FILE: toolchain/arch.sh
# Sourced by the userland build scripts: what differs between target architectures.
# VOS_ARCH is riscv64 (the default) or aarch64. Expects ROOT_DIR to be set.
#
#   VOS_TRIPLE        the target triple (riscv64-unknown-linux-musl, ...)
#   VOS_ARCH_FLAGS    clang flags that select the ISA and ABI, after --target
#   VOS_TARGET_FLAGS  --target plus VOS_ARCH_FLAGS
#   VOS_TAG           suffix of the build directories in build/third_party (rv64, aarch64)
#   VOS_OUT           where finished programs go (build/ for RISC-V, build/<arch>/ otherwise)
#   VOS_SYSROOT       the musl/libc++ sysroot (the Makefile exports it)
#   VOS_LINUX_ARCH    the architecture's name in the Linux source tree (riscv, arm64)
#   VOS_CMAKE_TOOLCHAIN  the CMake toolchain file
#   VOS_LLVM_TARGET   the LLVM back end that programs running on vOS need (RISCV, AArch64)

VOS_ARCH="${VOS_ARCH:-riscv64}"
case "${VOS_ARCH}" in
    riscv64)
        VOS_TRIPLE=riscv64-unknown-linux-musl
        VOS_ARCH_FLAGS=(-march=rv64gc -mabi=lp64d -mcmodel=medany)
        VOS_TAG=rv64
        VOS_OUT="${ROOT_DIR}/build"
        VOS_LINUX_ARCH=riscv
        VOS_LLVM_TARGET=RISCV
        ;;
    aarch64)
        VOS_TRIPLE=aarch64-unknown-linux-musl
        # Inline atomics: the sysroot's compiler-rt has no outline-atomics helpers.
        VOS_ARCH_FLAGS=(-mno-outline-atomics)
        VOS_TAG=aarch64
        VOS_OUT="${ROOT_DIR}/build/aarch64"
        VOS_LINUX_ARCH=arm64
        VOS_LLVM_TARGET=AArch64
        ;;
    *)
        echo "unknown VOS_ARCH ${VOS_ARCH}" >&2
        exit 1
        ;;
esac
if [ "${VOS_ARCH}" = riscv64 ]; then
    VOS_SYSROOT="${VOS_SYSROOT:-${ROOT_DIR}/sysroot}"
else
    VOS_SYSROOT="${VOS_SYSROOT:-${VOS_OUT}/sysroot}"
fi
VOS_TARGET_FLAGS=(--target="${VOS_TRIPLE}" "${VOS_ARCH_FLAGS[@]}")
VOS_CMAKE_TOOLCHAIN="${ROOT_DIR}/toolchain/vos-${VOS_ARCH}.cmake"

# Portable host LLVM/LLD tool discovery (macOS Homebrew or Linux PATH).
if [ -n "${LLVM_BIN:-}" ]; then
    VOS_LLVM_BIN="${LLVM_BIN}"
elif [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    VOS_LLVM_BIN="/opt/homebrew/opt/llvm/bin"
elif command -v clang >/dev/null 2>&1; then
    VOS_LLVM_BIN="$(dirname "$(command -v clang)")"
else
    VOS_LLVM_BIN=""
fi

if [ -n "${LLD_BIN:-}" ] && [ -x "${LLD_BIN}" ]; then
    VOS_LLD="${LLD_BIN}"
elif [ -x /opt/homebrew/opt/lld/bin/ld.lld ]; then
    VOS_LLD="/opt/homebrew/opt/lld/bin/ld.lld"
elif [ -n "${VOS_LLVM_BIN}" ] && [ -x "${VOS_LLVM_BIN}/ld.lld" ]; then
    VOS_LLD="${VOS_LLVM_BIN}/ld.lld"
else
    VOS_LLD="$(command -v ld.lld || true)"
fi

vos_find_llvm_tool() {
    local name="$1"
    local fallback="${2:-}"
    if [ -n "${VOS_LLVM_BIN}" ] && [ -x "${VOS_LLVM_BIN}/${name}" ]; then
        printf '%s\n' "${VOS_LLVM_BIN}/${name}"
    elif command -v "${name}" >/dev/null 2>&1; then
        command -v "${name}"
    elif [ -n "${fallback}" ] && command -v "${fallback}" >/dev/null 2>&1; then
        command -v "${fallback}"
    fi
}

VOS_AR="$(vos_find_llvm_tool llvm-ar ar)"
VOS_RANLIB="$(vos_find_llvm_tool llvm-ranlib ranlib)"
VOS_NM="$(vos_find_llvm_tool llvm-nm nm)"
VOS_STRIP="$(vos_find_llvm_tool llvm-strip strip)"
VOS_OBJCOPY="$(vos_find_llvm_tool llvm-objcopy objcopy)"

# The musl that vOS builds, and an identity for it (version and vOS's patches): build_musl.sh and
# build_shared_libs.sh start over when it changes, since musl's own make goes by file times only.
VOS_MUSL_VERSION="1.2.6"
# No FMA contraction: musl's math assumes each operation rounds on its own, as GCC does in C99 mode
VOS_MUSL_CFLAGS="-O2 -fno-stack-protector -ffp-contract=off"
vos_musl_id() {
    local ids="${VOS_MUSL_VERSION} ${VOS_MUSL_CFLAGS}" p
    for p in "${ROOT_DIR}"/toolchain/musl-patches/*.patch; do
        [ -f "${p}" ] && ids="${ids} $(basename "${p}"):$(vos_sha256_of "${p}")"
    done
    printf '%s\n' "${ids}"
}

vos_build_triple() {
    local arch os
    arch="$(uname -m | sed 's/arm64/aarch64/')"
    os="$(uname -s)"
    case "${os}" in
        Darwin) printf '%s-apple-darwin\n' "${arch}" ;;
        Linux) printf '%s-pc-linux-gnu\n' "${arch}" ;;
        *) printf '%s-unknown-%s\n' "${arch}" "$(printf '%s' "${os}" | tr '[:upper:]' '[:lower:]')" ;;
    esac
}

vos_cc_for_build() {
    if [ -n "${CC_FOR_BUILD:-}" ]; then
        printf '%s\n' "${CC_FOR_BUILD}"
    elif [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk ]; then
        printf '%s\n' "cc -isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"
    else
        printf '%s\n' "cc"
    fi
}

vos_sha256_check() {
    local expected="$1"
    local file="$2"
    if command -v sha256sum >/dev/null 2>&1; then
        printf '%s  %s\n' "${expected}" "${file}" | sha256sum -c - >/dev/null
    else
        printf '%s  %s\n' "${expected}" "${file}" | shasum -a 256 -c - >/dev/null
    fi
}

vos_sha256_of() {
    local file="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "${file}" | awk '{print $1}'
    else
        shasum -a 256 "${file}" | awk '{print $1}'
    fi
}

export VOS_ARCH VOS_SYSROOT
