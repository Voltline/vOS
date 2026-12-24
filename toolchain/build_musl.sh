#!/bin/bash
# FILE: toolchain/build_musl.sh
# Cross-compile static musl libc into the vOS sysroot (VOS_ARCH: riscv64 or aarch64)

set -euo pipefail

MUSL_VERSION="1.2.5"
MUSL_TARBALL="musl-${MUSL_VERSION}.tar.gz"
MUSL_URLS=(
    "https://github.com/kraj/musl/archive/refs/tags/v${MUSL_VERSION}.tar.gz"
    "https://github.com/ifduyue/musl/archive/refs/tags/v${MUSL_VERSION}.tar.gz"
    "https://musl.libc.org/releases/${MUSL_TARBALL}"
)

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
WORK_DIR="${ROOT_DIR}/build/third_party"
SRC_DIR="${WORK_DIR}/musl-${MUSL_VERSION}"
VOS_ARCH="${VOS_ARCH:-riscv64}"
if [ "${VOS_ARCH}" = "riscv64" ]; then
    BUILD_DIR="${WORK_DIR}/musl-build"
    SYSROOT_DIR="${ROOT_DIR}/sysroot"
else
    BUILD_DIR="${WORK_DIR}/musl-build-${VOS_ARCH}"
    SYSROOT_DIR="${ROOT_DIR}/build/${VOS_ARCH}/sysroot"
fi

if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
else
    LLVM_BIN="$(dirname "$(command -v clang)")"
fi

if [ -x /opt/homebrew/opt/lld/bin/ld.lld ]; then
    LLD_BIN="/opt/homebrew/opt/lld/bin/ld.lld"
else
    LLD_BIN="$(command -v ld.lld)"
fi

case "${VOS_ARCH}" in
    riscv64) CC_CMD="${LLVM_BIN}/clang --target=riscv64-unknown-linux-musl -march=rv64gc -mabi=lp64d -mcmodel=medany -fuse-ld=${LLD_BIN}" ;;
    aarch64) CC_CMD="${LLVM_BIN}/clang --target=aarch64-unknown-linux-musl -mno-outline-atomics -fuse-ld=${LLD_BIN}" ;;
    *) echo "unknown VOS_ARCH ${VOS_ARCH}" >&2; exit 1 ;;
esac

mkdir -p "${WORK_DIR}" "${BUILD_DIR}" "${SYSROOT_DIR}"

if [ ! -f "${WORK_DIR}/${MUSL_TARBALL}" ]; then
    downloaded=0
    for url in "${MUSL_URLS[@]}"; do
        echo "==> Downloading ${url}"
        if curl -fL --retry 2 -o "${WORK_DIR}/${MUSL_TARBALL}.tmp" "${url}"; then
            mv "${WORK_DIR}/${MUSL_TARBALL}.tmp" "${WORK_DIR}/${MUSL_TARBALL}"
            downloaded=1
            break
        fi
        rm -f "${WORK_DIR}/${MUSL_TARBALL}.tmp"
    done
    if [ "${downloaded}" -ne 1 ]; then
        echo "Error: failed to download ${MUSL_TARBALL} from all mirrors" >&2
        exit 1
    fi
fi

if [ ! -d "${SRC_DIR}" ]; then
    echo "==> Extracting ${MUSL_TARBALL}"
    tar -xzf "${WORK_DIR}/${MUSL_TARBALL}" -C "${WORK_DIR}"
fi

echo "==> Configuring musl ${MUSL_VERSION} (${VOS_ARCH} static)"
cd "${BUILD_DIR}"
"${SRC_DIR}/configure" \
    --target=${VOS_ARCH}-linux-musl \
    --prefix=/usr \
    --disable-shared \
    --enable-static \
    CC="${CC_CMD}" \
    AR="${LLVM_BIN}/llvm-ar" \
    RANLIB="${LLVM_BIN}/llvm-ranlib" \
    CFLAGS="-O2 -fno-stack-protector" \
    LIBCC=""

NPROC="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
echo "==> Building musl with -j${NPROC}"
make -j"${NPROC}"

echo "==> Installing musl into ${SYSROOT_DIR}/usr"
make DESTDIR="${SYSROOT_DIR}" install

echo "==> musl sysroot ready:"
ls -la "${SYSROOT_DIR}/usr/lib/libc.a" "${SYSROOT_DIR}/usr/lib/crt1.o"
