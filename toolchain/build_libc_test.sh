#!/bin/bash
# FILE: toolchain/build_libc_test.sh
# Cross-compile all of musl libc-test for vOS with libc-test's own Makefile: the api header
# checks, functional and regression tests both dynamically linked and static, the math tests,
# musl's internal tests, and the shared objects the dlopen and TLS tests load.
# Respects VOS_ARCH (riscv64 or aarch64) via toolchain/arch.sh.
#
# The tree goes to <out>/libc-test as libc-test lays it out (src/<suite>/<name>[-static].exe),
# with runtest and run-libc-test.sh, which runs every test and prints one line per failure.

set -euo pipefail

LIBC_TEST_REV="63e36e934e8f2bedf645303a90b64098e2af6c8f"
LIBC_TEST_SHORT="63e36e9"
LIBC_TEST_TARBALL="libc-test-63e36e934e8f.tar.gz"
# URL and the SHA-256 of what that host serves for this commit
LIBC_TEST_SOURCES=(
    "http://nsz.repo.hu/git/?p=libc-test;a=snapshot;h=${LIBC_TEST_REV};sf=tgz 1618dfc26618f9ca9a6e210404e282ccd4fa4fe4598344bada5c2ad40643aaa8"
    "https://repo.or.cz/libc-test.git/snapshot/${LIBC_TEST_REV}.tar.gz 1618dfc26618f9ca9a6e210404e282ccd4fa4fe4598344bada5c2ad40643aaa8"
    "https://github.com/Pandapip1/libc-test/archive/${LIBC_TEST_REV}.tar.gz 9a8b77c29648d006ef3a99f1df1f433da11d0e2c2c57898196724a5e366f81ff"
)

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"

WORK_DIR="${ROOT_DIR}/build/third_party"
SRC_DIR="${WORK_DIR}/libc-test-${LIBC_TEST_SHORT}"
OBJ_DIR="${WORK_DIR}/libc-test-obj-${VOS_TAG}"
OUT_DIR="${VOS_OUT}/libc-test"
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS
mkdir -p "${WORK_DIR}"

if [ ! -d "${SRC_DIR}" ]; then
    got=0
    for entry in "${LIBC_TEST_SOURCES[@]}"; do
        url="${entry% *}"; sha="${entry##* }"
        if [ ! -f "${WORK_DIR}/${LIBC_TEST_TARBALL}" ]; then
            echo "==> Downloading ${url}"
            curl -fL --retry 2 -o "${WORK_DIR}/${LIBC_TEST_TARBALL}.tmp" "${url}" || { rm -f "${WORK_DIR}/${LIBC_TEST_TARBALL}.tmp"; continue; }
            mv "${WORK_DIR}/${LIBC_TEST_TARBALL}.tmp" "${WORK_DIR}/${LIBC_TEST_TARBALL}"
        fi
        if [ "$(vos_sha256_of "${WORK_DIR}/${LIBC_TEST_TARBALL}")" = "${sha}" ]; then got=1; break; fi
        echo "==> ${LIBC_TEST_TARBALL} does not match ${url}'s checksum" >&2
        rm -f "${WORK_DIR}/${LIBC_TEST_TARBALL}"
    done
    if [ "${got}" -ne 1 ]; then
        echo "Error: no copy of ${LIBC_TEST_TARBALL} with a known checksum" >&2
        exit 1
    fi
    echo "==> Extracting ${LIBC_TEST_TARBALL}"
    tmp="$(mktemp -d "${WORK_DIR}/libc-test-x.XXXXXX")"
    tar -xzf "${WORK_DIR}/${LIBC_TEST_TARBALL}" -C "${tmp}"
    mv "${tmp}"/libc-test* "${SRC_DIR}"
    rmdir "${tmp}"
fi

# Build out of tree in OBJ_DIR (libc-test writes its objects next to the sources)
rm -rf "${OBJ_DIR}"
mkdir -p "${OBJ_DIR}"
cp -R "${SRC_DIR}/." "${OBJ_DIR}/"
cd "${OBJ_DIR}"

export VOS_ARCH VOS_SYSROOT
cat > config.mak << EOF
CC = ${ROOT_DIR}/toolchain/vos-cc-dyn
AR = ${VOS_AR}
RANLIB = ${VOS_RANLIB}
CFLAGS += -pipe -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wno-unused-function -Wno-missing-braces -Wno-unused -Wno-overflow
CFLAGS += -Wno-unknown-pragmas -fno-builtin -frounding-math
CFLAGS += -Werror=implicit-function-declaration -Werror=implicit-int -Werror=pointer-sign -Werror=pointer-arith
CFLAGS += -Wno-unused-command-line-argument
LDLIBS += -lpthread -lm -lrt -lcrypt -ldl -lresolv -lutil
EOF
# Build every binary and shared object without running anything
# The api header checks build with -pedantic-errors -Werror; clang warns about the tests' own
# style (old-style declarations, switch on a boolean), which gcc accepts, so those warnings stay off
cat > build.mk << 'EOF'
build: $(BINS) $(LIBS)
$(api.OBJS): CFLAGS += -Wno-strict-prototypes -Wno-switch-bool -Wno-gnu-offsetof-extensions
EOF

echo "==> Building libc-test (${VOS_ARCH}, -j${JOBS})"
make -f Makefile -f build.mk -k -j"${JOBS}" build > build.log 2>&1 || true

# Copy what was built: binaries and the shared objects the dlopen and TLS tests load
rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}"
find src \( -name '*.exe' -o -name '*.so' \) | sort > "${OUT_DIR}/built.list"
tar cf - -T "${OUT_DIR}/built.list" | (cd "${OUT_DIR}" && tar xf -)
cp src/common/runtest.exe "${OUT_DIR}/runtest"

# Tests to run: every program but runtest
grep -E '\.exe$' "${OUT_DIR}/built.list" | grep -vE '^src/common/' > "${OUT_DIR}/tests.list"

# What should have been built, to list the programs that did not compile or link
make -f Makefile -s debug 2>/dev/null | sed -n 's/^BINS //p' | tr ' ' '\n' | grep -E '\.exe$' | sort > expected.list
# (src/musl/pleval.exe is listed but never built: __pleval is not public, see pleval.mk)
comm -23 <(grep -v '^src/musl/pleval\.exe$' expected.list) <(grep -E '\.exe$' "${OUT_DIR}/built.list") > "${OUT_DIR}/build-failed.list" || true
cp build.log "${OUT_DIR}/build.log"

cat > "${OUT_DIR}/run-libc-test.sh" << 'RUNNER'
#!/bin/sh
# Run musl libc-test on vOS as libc-test's own Makefile would (runtest per program, from the
# tree's top so the dlopen tests find their objects) and print a machine-parseable summary.
# Argument: an optional substring that test paths must contain.
DIR="$(cd "$(dirname "$0")" && pwd)"
TIMEOUT="${LIBC_TEST_TIMEOUT:-5}"
FILTER="${1:-}"
PASS=0
FAIL=0
TOTAL=0

cd "$DIR" || exit 1
while IFS= read -r t <&3; do
    [ -z "$t" ] && continue
    if [ -n "$FILTER" ]; then
        case "$t" in
            *"$FILTER"*) ;;
            *) continue ;;
        esac
    fi
    TOTAL=$((TOTAL + 1))
    out=$("$DIR/runtest" -t "$TIMEOUT" "./$t" </dev/null 2>&1)
    rc=$?
    # As libc-test's own REPORT: a test fails when runtest says FAIL. The math tests print
    # "X" lines for results within their documented error bounds and still pass.
    if ! printf '%s\n' "$out" | grep -q '^FAIL'; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        first=$(printf '%s\n' "$out" | head -n 1)
        printf 'FAIL %s (rc=%d): %s\n' "$t" "$rc" "$first"
        [ -n "${LIBC_TEST_VERBOSE:-}" ] && printf '%s\n' "$out" | head -n 40 | sed 's/^/    /'
    fi
done 3< "$DIR/tests.list"

printf 'LIBC_TEST_SUMMARY: %d/%d passed (%d failed)\n' "$PASS" "$TOTAL" "$FAIL"
RUNNER
chmod +x "${OUT_DIR}/run-libc-test.sh"

echo "==> libc-test (${VOS_ARCH}): $(wc -l < "${OUT_DIR}/tests.list" | tr -d ' ') tests built, $(wc -l < "${OUT_DIR}/build-failed.list" | tr -d ' ') failed to build"
du -sh "${OUT_DIR}"
