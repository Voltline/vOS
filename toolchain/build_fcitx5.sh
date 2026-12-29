#!/bin/bash
# FILE: toolchain/build_fcitx5.sh
# Cross-compile fcitx5 5.1.12 for VOS_ARCH: the core, Utils and Config libraries and the
# fcitx5 server, all static (addons are registered with StaticAddonRegistry, no dlopen), with
# the libuv event loop and without D-Bus, X11, Wayland or the keyboard engine. The vOS frontend
# (user/fcitx5/vos) is built in as an addon, and so are fcitx5-hangul (Korean, over libhangul)
# and fcitx5-rime when librime is in the sysroot. Also builds what it needs: fmt 11.1.4, libuv
# 1.50.0 and libhangul 0.2.0 into the sysroot, and KDE's extra-cmake-modules 6.9.0 for the host.
#
# Output: build/<arch>/fcitx5-root (build/fcitx5-root for RISC-V), a /usr tree for the disk
# image: bin/fcitx5, share/fcitx5 (addon descriptions, data) and share/locale.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"
CMAKE_SYS_PROC="riscv64"
[ "${VOS_ARCH}" = "aarch64" ] && CMAKE_SYS_PROC="aarch64"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS PKG_CONFIG_PATH
mkdir -p "${THIRD_PARTY}" "${SYSROOT_USR}/lib" "${SYSROOT_USR}/include"

# name url sha256: fetch into build/third_party unless it is there, and check it
fetch() {
    local file="${THIRD_PARTY}/$1"
    if [ ! -f "${file}" ]; then
        # Retried: a TLS handshake can fail once and work the next time
        curl -fSL --retry 4 --retry-delay 2 --retry-all-errors "$2" -o "${file}.part"
        mv "${file}.part" "${file}"
    fi
    vos_sha256_check "$3" "${file}"
}

fetch extra-cmake-modules-6.9.0.tar.xz https://download.kde.org/stable/frameworks/6.9/extra-cmake-modules-6.9.0.tar.xz \
    cec06b25e166edb71a1a973641c4f5fc3c8712dde3fb3e639db586515cc1642e
fetch fmt-11.1.4.zip https://github.com/fmtlib/fmt/releases/download/11.1.4/fmt-11.1.4.zip \
    49b039601196e1a765e81c5c9a05a61ed3d33f23b3961323d7322e4fe213d3e6
fetch libuv-v1.50.0.tar.gz https://dist.libuv.org/dist/v1.50.0/libuv-v1.50.0.tar.gz \
    6dc2b39aa7fa66c04e2e015bf47738b84e1c6b86b8987d57dd432d149d77ee25
fetch fcitx5-5.1.12.tar.zst https://download.fcitx-im.org/fcitx5/fcitx5/fcitx5-5.1.12.tar.zst \
    887699b3b1c0f53f8affea716adc6d0a25c1fb80f584e975147a6592cbd7600e
fetch fcitx5-rime-5.1.10.tar.zst https://download.fcitx-im.org/fcitx5/fcitx5-rime/fcitx5-rime-5.1.10.tar.zst \
    0025bbf5f2e0ad2f90bfc6098c6af85a575326c9e71a10b45967fc89af648589

fetch libhangul-0.2.0.tar.gz https://github.com/libhangul/libhangul/releases/download/libhangul-0.2.0/libhangul-0.2.0.tar.gz \
    ea04e6a0cf4840a2a3b5641c1761068c78691036db839d0838f4e7a6553a5120
fetch fcitx5-hangul-5.1.6.tar.zst https://download.fcitx-im.org/fcitx5/fcitx5-hangul/fcitx5-hangul-5.1.6.tar.zst \
    69499bb49cd30d54d8c7d95243562c809d40510f86cf74c0b18eb28e6e237e56

cd "${THIRD_PARTY}"
[ -d extra-cmake-modules-6.9.0 ] || tar -xJf extra-cmake-modules-6.9.0.tar.xz
[ -d fmt-11.1.4 ] || unzip -q fmt-11.1.4.zip
[ -d libuv-v1.50.0 ] || tar -xzf libuv-v1.50.0.tar.gz
[ -d fcitx5-5.1.12 ] || zstd -dc fcitx5-5.1.12.tar.zst | tar -x
[ -d fcitx5-rime-5.1.10 ] || zstd -dc fcitx5-rime-5.1.10.tar.zst | tar -x
[ -d libhangul-0.2.0 ] || tar -xzf libhangul-0.2.0.tar.gz
[ -d fcitx5-hangul-5.1.6 ] || zstd -dc fcitx5-hangul-5.1.6.tar.zst | tar -x

CROSS=(
    -G Ninja
    -DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}"
    -DCMAKE_SYSROOT="${VOS_SYSROOT}"
    -DCMAKE_FIND_ROOT_PATH="${VOS_SYSROOT}"
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DCMAKE_INSTALL_LIBDIR=lib
)

# extra-cmake-modules: CMake files only, for the host
ECM="${THIRD_PARTY}/ecm-host"
if [ ! -f "${ECM}/share/ECM/cmake/ECMConfig.cmake" ]; then
    cmake -S extra-cmake-modules-6.9.0 -B ecm-build -DCMAKE_INSTALL_PREFIX="${ECM}" -DBUILD_TESTING=OFF \
        -DBUILD_HTML_DOCS=OFF -DBUILD_MAN_DOCS=OFF -DBUILD_QTHELP_DOCS=OFF > ecm-build.log 2>&1 || { tail -30 ecm-build.log; exit 1; }
    cmake --install ecm-build >> ecm-build.log 2>&1
fi

if [ ! -f "${SYSROOT_USR}/lib/libfmt.a" ]; then
    rm -rf "fmt-${VOS_TAG}-build"
    cmake -S fmt-11.1.4 -B "fmt-${VOS_TAG}-build" "${CROSS[@]}" -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
        -DFMT_TEST=OFF -DFMT_DOC=OFF -DBUILD_SHARED_LIBS=OFF > "fmt-${VOS_TAG}-build.log" 2>&1 || { tail -30 "fmt-${VOS_TAG}-build.log"; exit 1; }
    cmake --build "fmt-${VOS_TAG}-build" -j"${JOBS}" >> "fmt-${VOS_TAG}-build.log" 2>&1 || { tail -30 "fmt-${VOS_TAG}-build.log"; exit 1; }
    cmake --install "fmt-${VOS_TAG}-build" >> "fmt-${VOS_TAG}-build.log" 2>&1
fi

if [ ! -f "${SYSROOT_USR}/lib/libuv.a" ]; then
    rm -rf "libuv-${VOS_TAG}-build"
    cmake -S libuv-v1.50.0 -B "libuv-${VOS_TAG}-build" "${CROSS[@]}" -DCMAKE_INSTALL_PREFIX="${SYSROOT_USR}" \
        -DLIBUV_BUILD_SHARED=OFF -DLIBUV_BUILD_TESTS=OFF -DLIBUV_BUILD_BENCH=OFF > "libuv-${VOS_TAG}-build.log" 2>&1 || { tail -30 "libuv-${VOS_TAG}-build.log"; exit 1; }
    cmake --build "libuv-${VOS_TAG}-build" -j"${JOBS}" >> "libuv-${VOS_TAG}-build.log" 2>&1 || { tail -30 "libuv-${VOS_TAG}-build.log"; exit 1; }
    cmake --install "libuv-${VOS_TAG}-build" >> "libuv-${VOS_TAG}-build.log" 2>&1
    [ -f "${SYSROOT_USR}/lib/libuv.a" ] || ln -sf libuv_a.a "${SYSROOT_USR}/lib/libuv.a"
fi

# libhangul, static; its hanja table goes in the image from the source tree
if [ ! -f "${SYSROOT_USR}/lib/libhangul.a" ]; then
    rm -rf "libhangul-${VOS_TAG}-build"
    cmake -S libhangul-0.2.0 -B "libhangul-${VOS_TAG}-build" "${CROSS[@]}" -DCMAKE_INSTALL_PREFIX=/usr \
        -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DENABLE_UNIT_TEST=OFF > "libhangul-${VOS_TAG}-build.log" 2>&1 || { tail -30 "libhangul-${VOS_TAG}-build.log"; exit 1; }
    cmake --build "libhangul-${VOS_TAG}-build" -j"${JOBS}" --target hangul >> "libhangul-${VOS_TAG}-build.log" 2>&1 || { tail -30 "libhangul-${VOS_TAG}-build.log"; exit 1; }
    mkdir -p "${SYSROOT_USR}/include/hangul-1.0"
    cp libhangul-0.2.0/hangul/hangul.h "${SYSROOT_USR}/include/hangul-1.0/"
    cp "libhangul-${VOS_TAG}-build/hangul/libhangul.a" "${SYSROOT_USR}/lib/libhangul.a"
fi

# The vOS frontend, fcitx5-hangul, and fcitx5-rime when librime is there, as addons of the tree
SRC="${THIRD_PARTY}/fcitx5-5.1.12"
rm -rf "${SRC}/src/frontend/vos"
cp -R "${ROOT_DIR}/user/fcitx5/vos" "${SRC}/src/frontend/vos"
grep -q 'add_subdirectory(vos)' "${SRC}/src/frontend/CMakeLists.txt" || echo 'add_subdirectory(vos)' >> "${SRC}/src/frontend/CMakeLists.txt"
RIME=OFF
if [ -f "${SYSROOT_USR}/lib/librime.a" ]; then
    RIME=ON
    rm -rf "${SRC}/src/im/rime"
    cp -R "${THIRD_PARTY}/fcitx5-rime-5.1.10/src" "${SRC}/src/im/rime"
    # Linked in, not loaded from librime's shared object
    sed -i.orig -e 's/^Library=export:librime$/Library=rime/' "${SRC}/src/im/rime/rime-addon.conf.in.in"
    # In the menu bar as 拼, the way vOS names its input sources
    sed -i.orig -e 's/^Label=.*/Label=拼/' -e 's/^Name=Rime$/Name=Pinyin/' "${SRC}/src/im/rime/rime.conf.in"
fi
# fcitx5-rime's own top-level CMakeLists, as the tree builds it: librime is the static one in
# the sysroot (VOS::Rime) and its data is /usr/share/rime-data (build_rime.sh)
sed -i.orig -e '/^if (VOS_RIME)$/,/^endif()$/d' -e '/# VOS_RIME/d' "${SRC}/src/im/CMakeLists.txt"
cat >> "${SRC}/src/im/CMakeLists.txt" <<'EOF'
if (VOS_RIME)  # VOS_RIME
    set(REQUIRED_FCITX_VERSION 5.1.12)  # VOS_RIME
    set(RIME_TARGET VOS::Rime)  # VOS_RIME
    set(Rime_VERSION 1.13.1)  # VOS_RIME
    find_package(Threads REQUIRED)  # VOS_RIME
    if (NOT TARGET Pthread::Pthread)  # VOS_RIME
        add_library(Pthread::Pthread INTERFACE IMPORTED)  # VOS_RIME
        set_target_properties(Pthread::Pthread PROPERTIES INTERFACE_LINK_LIBRARIES Threads::Threads)  # VOS_RIME
    endif()  # VOS_RIME
    add_subdirectory(rime)  # VOS_RIME
    target_compile_definitions(rime PRIVATE RIME_DATA_DIR="/usr/share/rime-data" FCITX_RIME_VERSION="5.1.10"  # VOS_RIME
        FCITX_RIME_NO_DBUS FCITX_INSTALL_LOCALEDIR="${FCITX_INSTALL_LOCALEDIR}")  # VOS_RIME
endif()  # VOS_RIME
EOF
rm -rf "${SRC}/src/im/hangul"
cp -R "${THIRD_PARTY}/fcitx5-hangul-5.1.6/src" "${SRC}/src/im/hangul"
# Its conf names a shared library; here it is linked in like the others
sed -i.orig -e 's/^Library=libhangul$/Library=hangul/' -e 's/^Type=SharedLibrary$/Type=@FCITX_ADDON_TYPE@/' \
    "${SRC}/src/im/hangul/hangul-addon.conf.in.in"
sed -i.orig -e '/VOS_HANGUL/d' -e '/^set(REQUIRED_FCITX_VERSION 5.1.12)$/d' -e '/^set(HANGUL_TARGET VOS::Hangul)$/d' \
    -e '/^add_subdirectory(hangul)$/d' "${SRC}/src/im/CMakeLists.txt"
cat >> "${SRC}/src/im/CMakeLists.txt" <<'EOF'
set(REQUIRED_FCITX_VERSION 5.1.12)  # VOS_HANGUL
set(HANGUL_TARGET VOS::Hangul)  # VOS_HANGUL
add_subdirectory(hangul)  # VOS_HANGUL
target_compile_definitions(hangul PRIVATE FCITX_INSTALL_LOCALEDIR="${FCITX_INSTALL_LOCALEDIR}")  # VOS_HANGUL
EOF

# No pkg-config on the host: libuv comes in as a target made here, and pkg-config answers nothing
BUILD="${THIRD_PARTY}/fcitx5-${VOS_TAG}-build"
mkdir -p "${BUILD}"
cat > "${BUILD}/no-pkg-config" <<'EOF'
#!/bin/sh
[ "$1" = --version ] && { echo 0.29.2; exit 0; }
exit 1
EOF
chmod +x "${BUILD}/no-pkg-config"
cat > "${BUILD}/vos-deps.cmake" <<EOF
if (NOT TARGET LibUV::LibUV)
    add_library(LibUV::LibUV STATIC IMPORTED)
    set_target_properties(LibUV::LibUV PROPERTIES
        IMPORTED_LOCATION "${SYSROOT_USR}/lib/libuv.a"
        INTERFACE_INCLUDE_DIRECTORIES "${SYSROOT_USR}/include")
endif()
if (NOT TARGET VOS::Rime AND EXISTS "${SYSROOT_USR}/lib/librime.a")
    add_library(VOS::Rime STATIC IMPORTED)
    set_target_properties(VOS::Rime PROPERTIES
        IMPORTED_LOCATION "${SYSROOT_USR}/lib/librime.a"
        INTERFACE_INCLUDE_DIRECTORIES "${SYSROOT_USR}/include"
        INTERFACE_LINK_LIBRARIES "${SYSROOT_USR}/lib/libopencc.a;${SYSROOT_USR}/lib/libmarisa.a;${SYSROOT_USR}/lib/libleveldb.a;${SYSROOT_USR}/lib/libyaml-cpp.a")
endif()
if (NOT TARGET VOS::Hangul)
    add_library(VOS::Hangul STATIC IMPORTED)
    set_target_properties(VOS::Hangul PROPERTIES
        IMPORTED_LOCATION "${SYSROOT_USR}/lib/libhangul.a"
        INTERFACE_INCLUDE_DIRECTORIES "${SYSROOT_USR}/include/hangul-1.0")
endif()
EOF

cmake -S "${SRC}" -B "${BUILD}" "${CROSS[@]}" \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_PREFIX_PATH="${ECM}" \
    -DECM_DIR="${ECM}/share/ECM/cmake" \
    -DCMAKE_PROJECT_INCLUDE="${BUILD}/vos-deps.cmake" \
    -DPKG_CONFIG_EXECUTABLE="${BUILD}/no-pkg-config" \
    -DLIBUV_TARGET=LibUV::LibUV \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_SHARED_FCITX_ADDON=OFF \
    -DEVENT_LOOP_BACKEND=libuv -DUSE_SYSTEMD=OFF \
    -DENABLE_DBUS=OFF -DENABLE_X11=OFF -DENABLE_WAYLAND=OFF -DENABLE_KEYBOARD=OFF \
    -DENABLE_ENCHANT=OFF -DENABLE_EMOJI=OFF -DENABLE_LIBUUID=OFF -DBUILD_SPELL_DICT=OFF \
    -DENABLE_TEST=OFF -DENABLE_TESTING_ADDONS=OFF -DENABLE_XDGAUTOSTART=OFF -DENABLE_DOC=OFF \
    -DENABLE_SERVER=ON -DVOS_RIME="${RIME}" -DVOS_SYSROOT_USR="${SYSROOT_USR}" \
    > "${BUILD}.log" 2>&1 || { tail -40 "${BUILD}.log"; exit 1; }
cmake --build "${BUILD}" -j"${JOBS}" >> "${BUILD}.log" 2>&1 || { grep -m5 -B2 -A12 'error' "${BUILD}.log" | head -80; exit 1; }
STAGE="${VOS_OUT}/fcitx5-root"
rm -rf "${STAGE}"
DESTDIR="${STAGE}" cmake --install "${BUILD}" >> "${BUILD}.log" 2>&1 || { tail -30 "${BUILD}.log"; exit 1; }
# What the image needs: the server, addon descriptions, data and translations
rm -rf "${STAGE}/usr/include" "${STAGE}/usr/lib" "${STAGE}/usr/share/applications" "${STAGE}/usr/share/icons" \
       "${STAGE}/usr/share/metainfo" "${STAGE}/usr/share/dbus-1" "${STAGE}/usr/bin/fcitx5-diagnose" \
       "${STAGE}/usr/bin/fcitx5-configtool" "${STAGE}/usr/share/fcitx5/addon/spell.conf"
mkdir -p "${STAGE}/usr/share/libhangul/hanja"
cp "${THIRD_PARTY}/libhangul-0.2.0/data/hanja/hanja.txt" "${THIRD_PARTY}/libhangul-0.2.0/data/hanja/mssymbol.txt" \
    "${STAGE}/usr/share/libhangul/hanja/"
"${VOS_LLVM_BIN}/llvm-strip" "${STAGE}/usr/bin/fcitx5"
test -x "${STAGE}/usr/bin/fcitx5"
echo "==> fcitx5 5.1.12 (rime ${RIME}) in ${STAGE}"
