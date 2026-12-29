#!/bin/bash
# FILE: toolchain/build_rime.sh
# Cross-compile librime 1.13.1 for VOS_ARCH, static, with what it needs: yaml-cpp 0.8.0,
# leveldb 1.23, marisa-trie 0.2.6 and OpenCC 1.1.9 into the sysroot, and boost 1.87.0's headers
# (librime uses only header-only parts). No glog: logging is off.
#
# The same stack is built once for the host, for two things only the host can run quickly:
# OpenCC's dictionaries (opencc_dict) and Rime's deployment (rime_deployer), which compiles the
# pinyin schema and the essay word list into binary tables. Those files are the same on every
# little-endian 64-bit machine, so vOS gets them built and does not deploy on first use.
#
# Output:
#   sysroot/usr/lib/librime.a (and the libraries above), sysroot/usr/include/rime_api.h ...
#   build/rime-data: /usr/share/rime-data for the image (schemas, dictionaries, build/*.bin,
#   opencc/), shared by both architectures

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"
THIRD_PARTY="${ROOT_DIR}/build/third_party"
SYSROOT_USR="${VOS_SYSROOT}/usr"
JOBS="${JOBS:-8}"
HOST="${THIRD_PARTY}/rime-host"
DATA="${ROOT_DIR}/build/rime-data"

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

fetch boost-1.87.0-b2-nodocs.tar.xz https://github.com/boostorg/boost/releases/download/boost-1.87.0/boost-1.87.0-b2-nodocs.tar.xz \
    3abd7a51118a5dd74673b25e0a3f0a4ab1752d8d618f4b8cea84a603aeecc680
fetch librime-1.13.1.tar.gz https://github.com/rime/librime/archive/refs/tags/1.13.1.tar.gz \
    ae7eb6335139c044e438299b2ab9a0f630e665e8f5fe1f30a9416a2d1325b84e
fetch leveldb-1.23.tar.gz https://github.com/google/leveldb/archive/refs/tags/1.23.tar.gz \
    9a37f8a6174f09bd622bc723b55881dc541cd50747cbd08831c2a82d620f6d76
fetch marisa-trie-0.2.6.tar.gz https://github.com/s-yata/marisa-trie/archive/refs/tags/v0.2.6.tar.gz \
    1063a27c789e75afa2ee6f1716cc6a5486631dcfcb7f4d56d6485d2462e566de
fetch OpenCC-1.1.9.tar.gz https://github.com/BYVoid/OpenCC/archive/refs/tags/ver.1.1.9.tar.gz \
    ad4bcd8d87219a240a236d4a55c9decd2132a9436697d2882ead85c8939b0a99
fetch yaml-cpp-0.8.0.tar.gz https://github.com/jbeder/yaml-cpp/archive/refs/tags/0.8.0.tar.gz \
    fbe74bbdcee21d656715688706da3c8becfd946d92cd44705cc6098bb23b3a16
# For its key name table (X11's names, which librime uses)
fetch fcitx5-5.1.12.tar.zst https://download.fcitx-im.org/fcitx5/fcitx5/fcitx5-5.1.12.tar.zst \
    887699b3b1c0f53f8affea716adc6d0a25c1fb80f584e975147a6592cbd7600e
# Rime's data, at fixed commits
fetch rime-prelude-f841557.tar.gz https://github.com/rime/rime-prelude/archive/f84155789a78912f7b7dada7549618a7146345b7.tar.gz \
    90b701e9a1b6ec2456e4228d07c1010689ac4071e13fb045987eec1b17ab47d9
fetch rime-essay-231c194.tar.gz https://github.com/rime/rime-essay/archive/231c194e114d0cdd33cb8efb436d31faac55b8bc.tar.gz \
    239244600801628ce66a81f2e04ba555ca503a2407ab86a2fae697ec835fc70c
fetch rime-luna-pinyin-f37b542.tar.gz https://github.com/rime/rime-luna-pinyin/archive/f37b542c8cc41e79682e5e3040154ce6e3f17ff8.tar.gz \
    39b21cef74b0dbb0b43233be4089c3b3a39579b261d31473efb5054b5ebbeb95

cd "${THIRD_PARTY}"
[ -d librime-1.13.1 ] || tar -xzf librime-1.13.1.tar.gz
[ -d leveldb-1.23 ] || tar -xzf leveldb-1.23.tar.gz
[ -d marisa-trie-0.2.6 ] || tar -xzf marisa-trie-0.2.6.tar.gz
[ -d OpenCC-ver.1.1.9 ] || tar -xzf OpenCC-1.1.9.tar.gz
[ -d yaml-cpp-0.8.0 ] || tar -xzf yaml-cpp-0.8.0.tar.gz
[ -d fcitx5-5.1.12 ] || zstd -dc fcitx5-5.1.12.tar.zst | tar -x
# boost: the headers only
[ -d boost-1.87.0/boost ] || tar -xJf boost-1.87.0-b2-nodocs.tar.xz boost-1.87.0/boost boost-1.87.0/LICENSE_1_0.txt
BOOST_INC="${THIRD_PARTY}/boost-1.87.0"

# marisa has only autotools; this builds its library the same way for both
cat > marisa-trie-0.2.6/CMakeLists.txt <<'EOF'
cmake_minimum_required(VERSION 3.10)
project(marisa CXX)
file(GLOB_RECURSE MARISA_SOURCES lib/marisa/*.cc)
add_library(marisa STATIC ${MARISA_SOURCES})
target_include_directories(marisa PUBLIC include PRIVATE lib)
set_target_properties(marisa PROPERTIES CXX_STANDARD 17)
install(TARGETS marisa ARCHIVE DESTINATION lib)
install(DIRECTORY include/ DESTINATION include)
EOF

# librime: boost by its headers (CMake 4 has no FindBoost), X11 key names from fcitx5's table
if ! grep -q VOS_BOOST librime-1.13.1/CMakeLists.txt; then
    python3 - librime-1.13.1/CMakeLists.txt <<'EOF'
import re, sys
p = sys.argv[1]
s = open(p).read()
a = s.index("if(LINUX)\n  find_package(Boost")
b = s.index("if(Boost_FOUND)")
s = s[:a] + "# VOS_BOOST: header-only boost from VOS_BOOST_INCLUDE\nset(Boost_FOUND TRUE)\nset(Boost_INCLUDE_DIRS ${VOS_BOOST_INCLUDE})\nset(Boost_LIBRARIES \"\")\n" + s[b:]
open(p, "w").write(s)
EOF
fi
KEYSYM="${THIRD_PARTY}/rime-keysym"
mkdir -p "${KEYSYM}/X11"
{
    echo "/* X11 key names for librime, generated from fcitx5's keysymgen.h (the same values) */"
    echo "#ifndef XK_VoidSymbol"
    sed -n 's/^ *FcitxKey_\([A-Za-z0-9_]*\) = \(0x[0-9a-fA-F]*\),.*/#define XK_\1 \2/p' fcitx5-5.1.12/src/lib/fcitx-utils/keysymgen.h
    echo "#endif"
} > "${KEYSYM}/X11/keysym.h"

# OpenCC's data needs its own tool at build time: only the host build makes it
if ! grep -q VOS_OPENCC_DATA OpenCC-ver.1.1.9/CMakeLists.txt; then
    sed -i.orig -e 's/^add_subdirectory(data)$/if (NOT VOS_NO_OPENCC_DATA)  # VOS_OPENCC_DATA\n  add_subdirectory(data)\nendif()/' \
        -e 's/^add_subdirectory(test)$/# add_subdirectory(test)/' -e 's/^add_subdirectory(doc)$/# add_subdirectory(doc)/' \
        OpenCC-ver.1.1.9/CMakeLists.txt
fi

# The stack into prefix $1 with build directories tagged $2; the rest are CMake arguments
build_stack() {
    local prefix="$1" tag="$2"
    shift 2
    local common=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON
                  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF
                  -DCMAKE_PREFIX_PATH="${prefix}" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "$@")
    one() {
        local name="$1" src="$2"
        shift 2
        local dir="${name}-${tag}-build"
        [ -f "${dir}/.installed" ] && return 0
        rm -rf "${dir}"
        cmake -S "${src}" -B "${dir}" "${common[@]}" "$@" > "${dir}.log" 2>&1 || { tail -30 "${dir}.log"; exit 1; }
        cmake --build "${dir}" -j"${JOBS}" >> "${dir}.log" 2>&1 || { grep -m5 -B2 -A10 'error' "${dir}.log" | head -60; exit 1; }
        cmake --install "${dir}" >> "${dir}.log" 2>&1 || { tail -30 "${dir}.log"; exit 1; }
        touch "${dir}/.installed"
    }
    one yaml-cpp yaml-cpp-0.8.0 -DYAML_CPP_BUILD_TESTS=OFF -DYAML_CPP_BUILD_TOOLS=OFF -DYAML_CPP_BUILD_CONTRIB=OFF \
        -DYAML_BUILD_SHARED_LIBS=OFF -DYAML_CPP_FORMAT_SOURCE=OFF
    one leveldb leveldb-1.23 -DLEVELDB_BUILD_TESTS=OFF -DLEVELDB_BUILD_BENCHMARKS=OFF -DLEVELDB_INSTALL=ON \
        -DHAVE_SNAPPY=0 -DHAVE_CRC32C=0 -DHAVE_TCMALLOC=0
    one marisa marisa-trie-0.2.6
    one opencc OpenCC-ver.1.1.9 -DUSE_SYSTEM_MARISA=ON -DENABLE_GTEST=OFF -DENABLE_BENCHMARK=OFF -DBUILD_DOCUMENTATION=OFF \
        -DVOS_NO_OPENCC_DATA="${OPENCC_NO_DATA}" -DCMAKE_CXX_FLAGS="-I${prefix}/include"
    one librime librime-1.13.1 -DVOS_BOOST_INCLUDE="${BOOST_INC}" -DBUILD_STATIC=ON -DENABLE_LOGGING=OFF -DBUILD_TEST=OFF \
        -DENABLE_EXTERNAL_PLUGINS=OFF -DBUILD_DATA=OFF -DBUILD_SAMPLE=OFF -DENABLE_TIMESTAMP=OFF \
        -DCMAKE_CXX_FLAGS="-I${KEYSYM} -I${prefix}/include" -DBUILD_SHARED_LIBS="${RIME_SHARED}"
}

# ---- the host: tools and data ----
if [ ! -x "${HOST}/bin/rime_deployer" ] || [ ! -f "${DATA}/build/luna_pinyin.table.bin" ]; then
    # librime shared on the host: its tools are built only then
    OPENCC_NO_DATA=OFF RIME_SHARED=ON build_stack "${HOST}" host -DCMAKE_INSTALL_RPATH="${HOST}/lib"

    rm -rf "${DATA}"
    mkdir -p "${DATA}/opencc"
    for t in rime-prelude-f841557 rime-essay-231c194 rime-luna-pinyin-f37b542; do
        mkdir -p "${t}"
        tar -xzf "${t}.tar.gz" -C "${t}" --strip-components=1
        find "${t}" -maxdepth 1 \( -name '*.yaml' -o -name '*.txt' \) -exec cp {} "${DATA}/" \;
    done
    rm -f "${DATA}"/README*.txt "${DATA}"/LICENSE*.txt "${DATA}"/AUTHORS*.txt
    # Simplified Chinese by default; the user can switch schemas in Settings
    cat > "${DATA}/default.custom.yaml" <<'EOF'
# vOS: Simplified Chinese pinyin, nine candidates a page, Shift for English
patch:
  schema_list:
    - schema: luna_pinyin_simp
    - schema: luna_pinyin
  menu/page_size: 9
  ascii_composer/switch_key/Shift_L: commit_code
  ascii_composer/switch_key/Shift_R: commit_code
EOF
    # OpenCC's simplification tables, which luna_pinyin_simp uses
    cp OpenCC-ver.1.1.9/data/config/t2s.json "${DATA}/opencc/"
    cp opencc-host-build/data/TSPhrases.ocd2 opencc-host-build/data/TSCharacters.ocd2 "${DATA}/opencc/"
    # Deploy: compile the schemas and dictionaries into ${DATA}/build
    WORK="${THIRD_PARTY}/rime-deploy"
    rm -rf "${WORK}"
    mkdir -p "${WORK}"
    DYLD_LIBRARY_PATH="${HOST}/lib" "${HOST}/bin/rime_deployer" --build "${WORK}" "${DATA}" "${DATA}/build" > rime-deploy.log 2>&1 \
        || { tail -30 rime-deploy.log; exit 1; }
    rm -f "${DATA}/build/user.yaml" "${DATA}/build/installation.yaml"
    test -f "${DATA}/build/luna_pinyin.table.bin"
fi

# ---- vOS ----
CROSS=(-DCMAKE_TOOLCHAIN_FILE="${VOS_CMAKE_TOOLCHAIN}" -DCMAKE_SYSROOT="${VOS_SYSROOT}" -DCMAKE_FIND_ROOT_PATH="${VOS_SYSROOT}")
# No deployer thread: the sysroot's libc++abi is built without threads, so two threads entering
# one function-local static abort ("recursive initialization"). The data is compiled already, so
# the maintenance check that runs instead is short.
OPENCC_NO_DATA=ON RIME_SHARED=OFF build_stack "${SYSROOT_USR}" "${VOS_TAG}" "${CROSS[@]}" -DENABLE_THREADING=OFF
test -f "${SYSROOT_USR}/lib/librime.a"
echo "==> librime 1.13.1 in ${SYSROOT_USR}, Rime data in ${DATA}"
