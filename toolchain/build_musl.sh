#!/bin/bash
# FILE: toolchain/build_musl.sh
# Cross-compile static musl libc into the vOS sysroot (VOS_ARCH: riscv64 or aarch64)

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
MUSL_VERSION="${VOS_MUSL_VERSION}"
MUSL_TARBALL="musl-${MUSL_VERSION}.tar.gz"
MUSL_URLS=(
    "https://github.com/kraj/musl/archive/refs/tags/v${MUSL_VERSION}.tar.gz"
    "https://github.com/ifduyue/musl/archive/refs/tags/v${MUSL_VERSION}.tar.gz"
    "https://musl.libc.org/releases/${MUSL_TARBALL}"
)
WORK_DIR="${ROOT_DIR}/build/third_party"
SRC_DIR="${WORK_DIR}/musl-${MUSL_VERSION}"
if [ "${VOS_ARCH}" = "riscv64" ]; then
    BUILD_DIR="${WORK_DIR}/musl-build"
else
    BUILD_DIR="${WORK_DIR}/musl-build-${VOS_ARCH}"
fi
SYSROOT_DIR="${VOS_SYSROOT}"

LLVM_BIN="${VOS_LLVM_BIN}"
LLD_BIN="${VOS_LLD}"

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

# vOS's changes to musl (toolchain/musl-patches/*.patch, in order) go into the source tree that
# both this static build and build_shared_libs.sh use; a fresh tree when the patches change
MUSL_ID="$(vos_musl_id)"
if [ -d "${SRC_DIR}" ] && [ "$(cat "${SRC_DIR}/.vos-musl-id" 2>/dev/null)" != "${MUSL_ID}" ]; then
    rm -rf "${SRC_DIR}"
fi
if [ ! -d "${SRC_DIR}" ]; then
    echo "==> Extracting ${MUSL_TARBALL}"
    tar -xzf "${WORK_DIR}/${MUSL_TARBALL}" -C "${WORK_DIR}"
    for p in "${ROOT_DIR}"/toolchain/musl-patches/*.patch; do
        [ -f "${p}" ] || continue
        echo "==> Applying $(basename "${p}")"
        patch -d "${SRC_DIR}" -p1 --forward --no-backup-if-mismatch < "${p}"
    done
    printf '%s\n' "${MUSL_ID}" > "${SRC_DIR}/.vos-musl-id"
fi

if [ "$(cat "${BUILD_DIR}/.vos-musl-id" 2>/dev/null)" != "${MUSL_ID}" ]; then
    rm -rf "${BUILD_DIR}"
    mkdir -p "${BUILD_DIR}"
fi

echo "==> Configuring musl ${MUSL_VERSION} (${VOS_ARCH} static)"
cd "${BUILD_DIR}"
"${SRC_DIR}/configure" \
    --target=${VOS_ARCH}-linux-musl \
    --prefix=/usr \
    --disable-shared \
    --enable-static \
    CC="${CC_CMD}" \
    AR="${VOS_AR}" \
    RANLIB="${VOS_RANLIB}" \
    CFLAGS="${VOS_MUSL_CFLAGS}" \
    LIBCC=""

NPROC="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
echo "==> Building musl with -j${NPROC}"
make -j"${NPROC}"

echo "==> Installing musl into ${SYSROOT_DIR}/usr"
make DESTDIR="${SYSROOT_DIR}" install
printf '%s\n' "${MUSL_ID}" > "${BUILD_DIR}/.vos-musl-id"

echo "==> musl sysroot ready:"
ls -la "${SYSROOT_DIR}/usr/lib/libc.a" "${SYSROOT_DIR}/usr/lib/crt1.o"
