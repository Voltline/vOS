#!/bin/bash
# FILE: toolchain/build_sqlite.sh
# Cross-compile SQLite 3.47.2 amalgamation (static, -fPIC) into the vOS sysroot for VOS_ARCH.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"

VER=3.47.2
AMAL=sqlite-amalgamation-3470200
SHA256=aa73d8748095808471deaa8e6f34aa700e37f2f787f4425744f53fdd15a89c40
SRC="${THIRD_PARTY}/${AMAL}"
ZIP="${SRC}.zip"
BUILD="${THIRD_PARTY}/sqlite-${VOS_TAG}-build"
CC_VOS="${ROOT_DIR}/toolchain/vos-cc"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib/pkgconfig" "${SYSROOT_USR}/include"

if [ ! -f "${ZIP}" ]; then
    curl -fSL --retry 3 "https://www.sqlite.org/2024/${AMAL}.zip" -o "${ZIP}.part"
    mv "${ZIP}.part" "${ZIP}"
fi
vos_sha256_check "${SHA256}" "${ZIP}"
[ -d "${SRC}" ] || unzip -q -o "${ZIP}" -d "${THIRD_PARTY}"

rm -rf "${BUILD}"
mkdir -p "${BUILD}"
"${CC_VOS}" -O2 -fPIC \
    -DSQLITE_THREADSAFE=1 \
    -DSQLITE_ENABLE_FTS5 \
    -DSQLITE_ENABLE_RTREE \
    -DSQLITE_ENABLE_COLUMN_METADATA \
    -DSQLITE_ENABLE_DBSTAT_VTAB \
    -DSQLITE_DQS=0 \
    -I"${SRC}" \
    -c "${SRC}/sqlite3.c" -o "${BUILD}/sqlite3.o"

rm -f "${SYSROOT_USR}/lib/libsqlite3.a"
"${VOS_AR}" rcs "${SYSROOT_USR}/lib/libsqlite3.a" "${BUILD}/sqlite3.o"
cp "${SRC}/sqlite3.h" "${SRC}/sqlite3ext.h" "${SYSROOT_USR}/include/"

cat > "${SYSROOT_USR}/lib/pkgconfig/sqlite3.pc" <<EOF
prefix=${SYSROOT_USR}
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: SQLite
Description: SQL database engine
Version: ${VER}
Libs: -L\${libdir} -lsqlite3 -lm -lpthread
Cflags: -I\${includedir}
EOF

echo "==> sqlite3 ${VER} installed in ${SYSROOT_USR}"
