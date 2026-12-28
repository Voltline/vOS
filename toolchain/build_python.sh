#!/bin/bash
# FILE: toolchain/build_python.sh
# Cross-compile CPython 3.13.11 for vOS (VOS_ARCH) into <out>/python-root, install pip from
# ensurepip's bundled wheel, and stage Lib/test/ separately into <out>/python-test.
#
# Set PYTHON_STATIC=1 for a static binary with built-in extension modules (Stage 1 bring-up).
# The default builds a PIE dynamic binary using toolchain/vos-cc-dyn and shared .so extensions
# in /usr/lib/python3.13/lib-dynload/.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
OUT_ROOT="${VOS_OUT}/python-root"
TEST_ROOT="${VOS_OUT}/python-test"
JOBS="${JOBS:-8}"
PYTHON_STATIC="${PYTHON_STATIC:-0}"

VER=3.13.11
SHA256=16ede7bb7cdbfa895d11b0642fa0e523f291e6487194d53cf6d3b338c3a17ea2
SRC="${THIRD_PARTY}/Python-${VER}"
TAR="${SRC}.tar.xz"

if [ "${PYTHON_STATIC}" = "1" ]; then
    BUILD="${THIRD_PARTY}/python-${VOS_TAG}-static-build"
    CC_WRAP="${ROOT_DIR}/toolchain/vos-cc"
    LDFLAGS_EXTRA="-L${SYSROOT_USR}/lib"
else
    BUILD="${THIRD_PARTY}/python-${VOS_TAG}-build"
    CC_WRAP="${ROOT_DIR}/toolchain/vos-cc-dyn"
    LDFLAGS_EXTRA="-L${SYSROOT_USR}/lib -Wl,--export-dynamic"
fi

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}"

if [ ! -f "${TAR}" ]; then
    curl -fSL --retry 3 "https://www.python.org/ftp/python/${VER}/Python-${VER}.tar.xz" -o "${TAR}.part"
    mv "${TAR}.part" "${TAR}"
fi
vos_sha256_check "${SHA256}" "${TAR}"
[ -d "${SRC}" ] || tar -xJf "${TAR}" -C "${THIRD_PARTY}"

# Find a matching 3.13 host interpreter for cross-compilation (build-python).
BUILD_PYTHON=""
for cand in python3.13 python3; do
    if command -v "${cand}" >/dev/null 2>&1; then
        cver="$("${cand}" -c 'import sys; print(f"{sys.version_info[0]}.{sys.version_info[1]}")' 2>/dev/null || true)"
        if [ "${cver}" = "3.13" ]; then
            BUILD_PYTHON="$(command -v "${cand}")"
            break
        fi
    fi
done
if [ -z "${BUILD_PYTHON}" ]; then
    HOST_BUILD="${THIRD_PARTY}/python-host-build"
    mkdir -p "${HOST_BUILD}"
    (
        cd "${HOST_BUILD}"
        if [ ! -f Makefile ]; then
            "${SRC}/configure" --disable-test-modules > "${HOST_BUILD}.log" 2>&1 || { tail -40 "${HOST_BUILD}.log"; exit 1; }
        fi
        make -j"${JOBS}" python >> "${HOST_BUILD}.log" 2>&1 || { tail -40 "${HOST_BUILD}.log"; exit 1; }
    )
    BUILD_PYTHON="${HOST_BUILD}/python"
fi

mkdir -p "${BUILD}/Modules"
CONFIG_SITE="${BUILD}/config.site"
cat > "${CONFIG_SITE}" <<EOF
ac_cv_file__dev_ptmx=yes
ac_cv_file__dev_ptc=no
ac_cv_buggy_getaddrinfo=no
ac_cv_working_tzset=yes
ac_cv_have_long_long_format=yes
ac_cv_pthread_is_default=yes
ac_cv_have_chflags=no
ac_cv_have_lchflags=no
ac_cv_func_getrandom=yes
ac_cv_func_getentropy=yes
ac_cv_func_memfd_create=yes
EOF

if [ "${PYTHON_STATIC}" = "1" ]; then
    cat > "${BUILD}/Modules/Setup.local" <<EOF
*static*
zlib zlibmodule.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -lz
_bz2 _bz2module.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -lbz2
_lzma _lzmamodule.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -llzma
_ctypes _ctypes/_ctypes.c _ctypes/callbacks.c _ctypes/callproc.c _ctypes/stgdict.c _ctypes/cfield.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -lffi
pyexpat pyexpat.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -lexpat
_sqlite3 _sqlite/blob.c _sqlite/connection.c _sqlite/cursor.c _sqlite/microprotocols.c _sqlite/module.c _sqlite/prepare_protocol.c _sqlite/row.c _sqlite/statement.c _sqlite/util.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -lsqlite3 -lm
_ssl _ssl.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -lssl -lcrypto -lm
_hashlib _hashopenssl.c -I${SYSROOT_USR}/include -L${SYSROOT_USR}/lib -lcrypto -lm
*disabled*
_curses
_curses_panel
EOF
else
    cat > "${BUILD}/Modules/Setup.local" <<EOF
*disabled*
_curses
_curses_panel
EOF
fi

(
    cd "${BUILD}"
    if [ ! -f Makefile ]; then
        mkdir -p "${BUILD}/Modules"
        CC="${CC_WRAP}" \
        AR="${VOS_AR}" \
        RANLIB="${VOS_RANLIB}" \
        READELF="$(vos_find_llvm_tool llvm-readelf readelf)" \
        CFLAGS="-O2 -fPIC" \
        CPPFLAGS="-I${SYSROOT_USR}/include" \
        LDFLAGS="${LDFLAGS_EXTRA}" \
        PKG_CONFIG_LIBDIR="${SYSROOT_USR}/lib/pkgconfig" \
        PKG_CONFIG_SYSROOT_DIR="" \
        CONFIG_SITE="${CONFIG_SITE}" \
        "${SRC}/configure" \
            --host="${VOS_TRIPLE}" \
            --build="$(vos_build_triple)" \
            --with-build-python="${BUILD_PYTHON}" \
            --prefix=/usr \
            --with-openssl="${SYSROOT_USR}" \
            --with-system-expat \
            --with-system-ffi \
            --disable-shared \
            --disable-ipv6 \
            --without-ensurepip \
            --disable-test-modules \
            --with-tzpath=/usr/share/zoneinfo \
            > "${BUILD}.log" 2>&1 || { tail -60 "${BUILD}.log"; exit 1; }
    fi
    make -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { tail -60 "${BUILD}.log"; exit 1; }
    rm -rf "${OUT_ROOT}"
    mkdir -p "${OUT_ROOT}"
    make DESTDIR="${OUT_ROOT}" install >> "${BUILD}.log" 2>&1 || { tail -60 "${BUILD}.log"; exit 1; }
)

PY_LIB="${OUT_ROOT}/usr/lib/python3.13"
# Strip binary and shared extension modules.
"${VOS_STRIP}" --strip-unneeded "${OUT_ROOT}/usr/bin/python3.13"
if [ -d "${PY_LIB}/lib-dynload" ]; then
    find "${PY_LIB}/lib-dynload" -name '*.so' -exec "${VOS_STRIP}" --strip-unneeded {} +
fi

# Install pip from CPython's bundled wheel (pure Python).
PIP_WHL="$(ls "${SRC}"/Lib/ensurepip/_bundled/pip-*.whl 2>/dev/null | head -n 1 || true)"
if [ -n "${PIP_WHL}" ]; then
    mkdir -p "${PY_LIB}/site-packages"
    "${BUILD_PYTHON}" -m zipfile -e "${PIP_WHL}" "${PY_LIB}/site-packages"
    cat > "${OUT_ROOT}/usr/bin/pip3" <<'EOF'
#!/usr/bin/python3
import sys
from pip._internal.cli.main import main
if __name__ == "__main__":
    sys.exit(main())
EOF
    chmod +x "${OUT_ROOT}/usr/bin/pip3"
    ln -sf pip3 "${OUT_ROOT}/usr/bin/pip"
fi

# Ensure python/python3 symlinks exist.
ln -sf python3.13 "${OUT_ROOT}/usr/bin/python3"
ln -sf python3 "${OUT_ROOT}/usr/bin/python"

# Stage Lib/test separately so normal images stay compact.
rm -rf "${TEST_ROOT}"
mkdir -p "${TEST_ROOT}"
if [ -d "${SRC}/Lib/test" ]; then
    cp -R "${SRC}/Lib/test" "${TEST_ROOT}/test"
fi

# Trim desktop/build bloat from the runtime root.
rm -rf "${PY_LIB}/idlelib" "${PY_LIB}/tkinter" "${PY_LIB}/turtledemo" "${PY_LIB}/turtle.py" \
       "${PY_LIB}/ensurepip" "${PY_LIB}/test" "${PY_LIB}/config-3.13-"* \
       "${OUT_ROOT}/usr/lib/libpython3.13.a" "${OUT_ROOT}/usr/share/man" \
       "${OUT_ROOT}/usr/include/python3.13" "${OUT_ROOT}/usr/lib/pkgconfig" \
       "${OUT_ROOT}/usr/bin/idle3"* "${OUT_ROOT}/usr/bin/pydoc3"* \
       "${OUT_ROOT}/usr/bin/python3.13-config" "${OUT_ROOT}/usr/bin/python3-config"
find "${OUT_ROOT}" -type d -name '__pycache__' -exec rm -rf {} +

echo "==> CPython ${VER} (static=${PYTHON_STATIC}) installed in ${OUT_ROOT}"
du -sh "${OUT_ROOT}"
