#!/bin/bash
# FILE: toolchain/build_rustc.sh
# Cross-compile Rust 1.100.1 (rustc, cargo, and std) to run on vOS (VOS_ARCH), with the vOS target
# as the host: riscv64-vos-linux-musl or aarch64-vos-linux-musl, which toolchain/rust/rustc-patches
# make built-in targets of rustc, the same as toolchain/rust/*.json. The tree goes to
# <out>/rust-root, which the disk image takes as /usr: bin/rustc and bin/cargo, their
# shared libraries in lib/, and std for the target in lib/rustlib/<target>/lib.
#
# On vOS, rustc links with the system's cc (clang) like on Linux, and programs come out static,
# as vos-cargo makes them. rustc and cargo themselves are dynamically linked, against
# librustc_driver and libstd as shared libraries (rustc loads procedural macros as shared
# libraries), musl's libc.so, and libc++.so.1; LLVM is inside librustc_driver. libunwind is LLVM's,
# compiled into std (llvm-libunwind = "in-tree").
#
# Rust's own build (x.py, "bootstrap") first builds LLVM and a compiler for this machine, then
# LLVM, rustc, and cargo for vOS with them: an hour or two the first time. The build directory is
# shared between the architectures, so the second one reuses the first's compiler for this
# machine. The source archive comes from static.rust-lang.org, and x.py downloads its own stage 0
# compiler from there (RUSTUP_DIST_SERVER names a mirror for both); the crates are in the
# archive.

set -euo pipefail
unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH RUSTFLAGS CARGO_BUILD_TARGET

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
OUT_ROOT="${VOS_OUT}/rust-root"
JOBS="${JOBS:-8}"

# The release that vos-cargo pins
RUST_VER="1.100.1"
RUST_SHA256="0478d9d8c0e462dfc51bc277c77dab80de8f93d83a39ad8f258bf92e6678a5ad"
RUST_SRC="${THIRD_PARTY}/rustc-${RUST_VER}-src"
RUST_BUILD="${THIRD_PARTY}/rust-${RUST_VER}-build"
DIST_SERVER="${RUSTUP_DIST_SERVER:-https://static.rust-lang.org}"
DIST_SERVER="${DIST_SERVER%/}"

case "${VOS_ARCH}" in
    riscv64) RUST_TARGET=riscv64-vos-linux-musl ;;
    aarch64) RUST_TARGET=aarch64-vos-linux-musl ;;
esac
# LLVM's back ends: this machine's (for build scripts and procedural macros) and both of vOS's.
# The same list for both architectures, so that the LLVM for this machine is built once.
case "$(uname -m)" in
    x86_64|amd64) LLVM_TARGETS="X86;AArch64;RISCV" ;;
    arm64|aarch64) LLVM_TARGETS="AArch64;RISCV" ;;
    *) echo "build_rustc.sh: no LLVM back end known for $(uname -m)" >&2; exit 1 ;;
esac

PYTHON="$(command -v python3 || true)"
if [ -z "${PYTHON}" ]; then
    echo "build_rustc.sh: python3 is needed (Rust's build runs x.py)" >&2
    exit 1
fi
for tool in cmake ninja; do
    if ! command -v "${tool}" > /dev/null 2>&1 && [ ! -x "/opt/homebrew/bin/${tool}" ]; then
        echo "build_rustc.sh: ${tool} is needed (make doctor lists what is missing)" >&2
        exit 1
    fi
done
export PATH="${PATH}:/opt/homebrew/bin"

# 1. The source, with vOS's patches once
mkdir -p "${THIRD_PARTY}"
TARBALL="${RUST_SRC}.tar.xz"
if [ ! -f "${TARBALL}" ]; then
    echo "==> Downloading the Rust ${RUST_VER} source"
    vos_download "${DIST_SERVER}/dist/rustc-${RUST_VER}-src.tar.xz" "${TARBALL}"
fi
vos_sha256_check "${RUST_SHA256}" "${TARBALL}"
PATCH_ID="$(cat "${ROOT_DIR}"/toolchain/rust/rustc-patches/*.patch | cksum | awk '{print $1}')"
if [ ! -f "${RUST_SRC}/.vos-patches" ] || [ "$(cat "${RUST_SRC}/.vos-patches")" != "${PATCH_ID}" ]; then
    echo "==> Unpacking the Rust ${RUST_VER} source"
    rm -rf "${RUST_SRC}"
    tar -xJf "${TARBALL}" -C "${THIRD_PARTY}"
    for p in "${ROOT_DIR}"/toolchain/rust/rustc-patches/*.patch; do
        echo "==> Applying $(basename "${p}")"
        patch -d "${RUST_SRC}" -p1 --quiet < "${p}"
    done
    echo "${PATCH_ID}" > "${RUST_SRC}/.vos-patches"
fi

# 2. The compilers for vOS under names bootstrap can be given: the target's triple fixed in each
WRAP_DIR="${RUST_BUILD}/vos-cc/${VOS_ARCH}"
mkdir -p "${WRAP_DIR}"
for name in cc c++; do
    cxx=0
    [ "${name}" = c++ ] && cxx=1
    printf '#!/bin/bash\nexport VOS_ARCH=%s VOS_HOST_CXX=%s\nexec "%s" "$@"\n' "${VOS_ARCH}" "${cxx}" \
        "${ROOT_DIR}/toolchain/rust/vos-host-cc" > "${WRAP_DIR}/vos-host-${name}.tmp"
    chmod +x "${WRAP_DIR}/vos-host-${name}.tmp"
    mv "${WRAP_DIR}/vos-host-${name}.tmp" "${WRAP_DIR}/${RUST_TARGET}-${name}"
done
HOST_CC="${VOS_LLVM_BIN:+${VOS_LLVM_BIN}/}clang"
HOST_CXX="${VOS_LLVM_BIN:+${VOS_LLVM_BIN}/}clang++"
if [ "$(uname -s)" = Darwin ]; then
    # Apple's compiler for this machine's LLVM and rustc, as Rust's own builds for macOS use
    HOST_CC=cc
    HOST_CXX=c++
fi

# 3. bootstrap.toml for this architecture
cat > "${RUST_SRC}/bootstrap.toml" <<EOF
# Written by toolchain/build_rustc.sh
change-id = "ignore"
profile = "dist"

[llvm]
download-ci-llvm = false
targets = "${LLVM_TARGETS}"
experimental-targets = ""
ninja = true
assertions = false
plugins = false
static-libstdcpp = false

[build]
build-dir = "${RUST_BUILD}"
host = ["${RUST_TARGET}"]
target = ["${RUST_TARGET}"]
extended = true
tools = ["cargo"]
docs = false
vendor = true
locked-deps = true
jobs = ${JOBS}

[rust]
channel = "stable"
debuginfo-level = 0
llvm-libunwind = "in-tree"
lld = false
llvm-bitcode-linker = false
deny-warnings = false

[dist]
compression-formats = ["gz"]
compression-profile = "fast"

[target.${RUST_TARGET}]
cc = "${WRAP_DIR}/${RUST_TARGET}-cc"
cxx = "${WRAP_DIR}/${RUST_TARGET}-c++"
linker = "${WRAP_DIR}/${RUST_TARGET}-cc"
ar = "${VOS_AR}"
ranlib = "${VOS_RANLIB}"
musl-root = "${VOS_SYSROOT}/usr"
crt-static = false
EOF
if [ "$(uname -s)" != Darwin ]; then
    BUILD_TRIPLE="$(uname -m)-unknown-linux-gnu"
    cat >> "${RUST_SRC}/bootstrap.toml" <<EOF

[target.${BUILD_TRIPLE}]
cc = "${HOST_CC}"
cxx = "${HOST_CXX}"
EOF
fi

# 4. Build: rustc, std, and cargo, as the tarballs Rust releases. cargo links the sysroot's OpenSSL
# and zlib (build_openssl.sh, build_zlib.sh) statically, for its downloads over HTTPS.
UPPER="$(echo "${RUST_TARGET}" | tr 'a-z-' 'A-Z_')"
export "${UPPER}_OPENSSL_DIR=${VOS_SYSROOT}/usr" "${UPPER}_OPENSSL_STATIC=1"
if [ ! -f "${VOS_SYSROOT}/usr/lib/libssl.a" ]; then
    echo "build_rustc.sh: the sysroot has no OpenSSL yet (toolchain/build_openssl.sh builds it)" >&2
    exit 1
fi
echo "==> Building Rust ${RUST_VER} for ${RUST_TARGET}"
(cd "${RUST_SRC}" && RUSTUP_DIST_SERVER="${DIST_SERVER}" "${PYTHON}" x.py dist rustc rust-std cargo)

# 5. The tree for /usr, as the tarballs' own installer lays it out
rm -rf "${OUT_ROOT}" "${RUST_BUILD}/vos-install"
mkdir -p "${OUT_ROOT}" "${RUST_BUILD}/vos-install"
for comp in rustc rust-std cargo; do
    tar -xzf "${RUST_BUILD}/dist/${comp}-${RUST_VER}-${RUST_TARGET}.tar.gz" -C "${RUST_BUILD}/vos-install"
    (cd "${RUST_BUILD}/vos-install/${comp}-${RUST_VER}-${RUST_TARGET}" \
        && ./install.sh --prefix="${OUT_ROOT}" --disable-ldconfig > /dev/null)
done
# The installer's own records: nothing on vOS uninstalls this way
rm -f "${OUT_ROOT}"/lib/rustlib/{install.log,uninstall.sh,manifest-*,components,rust-installer-version}
rm -rf "${OUT_ROOT}/share/doc"
# The programs and shared libraries, not the scripts beside them (rust-gdb and the like)
for f in "${OUT_ROOT}"/bin/* "${OUT_ROOT}"/lib/*.so; do
    if [ "$(head -c 4 "${f}" | od -An -c | tr -d ' ')" = '177ELF' ]; then
        "${VOS_STRIP}" --strip-unneeded "${f}"
    fi
done

echo "==> Rust ${RUST_VER} for vOS ${VOS_ARCH} in ${OUT_ROOT}:"
ls -lh "${OUT_ROOT}/bin" "${OUT_ROOT}/lib"
