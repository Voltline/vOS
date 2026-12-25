#!/bin/bash
# FILE: toolchain/build_libc_test.sh
# Cross-compile musl libc-test (functional + regression suites) for vOS.
# Respects VOS_ARCH (riscv64 or aarch64) via toolchain/arch.sh.

set -euo pipefail

LIBC_TEST_REV="63e36e934e8f2bedf645303a90b64098e2af6c8f"
LIBC_TEST_SHORT="63e36e9"
LIBC_TEST_TARBALL="libc-test-63e36e934e8f.tar.gz"
LIBC_TEST_SHA256="1618dfc26618f9ca9a6e210404e282ccd4fa4fe4598344bada5c2ad40643aaa8"
LIBC_TEST_URLS=(
    "http://nsz.repo.hu/git/?p=libc-test;a=snapshot;h=${LIBC_TEST_REV};sf=tgz"
    "https://repo.or.cz/libc-test.git/snapshot/${LIBC_TEST_REV}.tar.gz"
)

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"

WORK_DIR="${ROOT_DIR}/build/third_party"
SRC_DIR="${WORK_DIR}/libc-test-${LIBC_TEST_SHORT}"
OBJ_DIR="${WORK_DIR}/libc-test-obj-${VOS_TAG}"
OUT_DIR="${VOS_OUT}/libc-test"

if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
else
    LLVM_BIN="$(dirname "$(command -v clang)")"
fi
AR_BIN="${LLVM_BIN}/llvm-ar"
VOS_CC="${ROOT_DIR}/toolchain/vos-cc"

mkdir -p "${WORK_DIR}" "${OBJ_DIR}" "${OUT_DIR}/functional" "${OUT_DIR}/regression"

if [ ! -f "${WORK_DIR}/${LIBC_TEST_TARBALL}" ]; then
    downloaded=0
    for url in "${LIBC_TEST_URLS[@]}"; do
        echo "==> Downloading ${url}"
        if curl -fL --retry 2 -o "${WORK_DIR}/${LIBC_TEST_TARBALL}.tmp" "${url}"; then
            mv "${WORK_DIR}/${LIBC_TEST_TARBALL}.tmp" "${WORK_DIR}/${LIBC_TEST_TARBALL}"
            downloaded=1
            break
        fi
        rm -f "${WORK_DIR}/${LIBC_TEST_TARBALL}.tmp"
    done
    if [ "${downloaded}" -ne 1 ]; then
        echo "Error: failed to download ${LIBC_TEST_TARBALL}" >&2
        exit 1
    fi
fi

actual_sha="$(shasum -a 256 "${WORK_DIR}/${LIBC_TEST_TARBALL}" | awk '{print $1}')"
if [ "${actual_sha}" != "${LIBC_TEST_SHA256}" ]; then
    echo "Error: SHA-256 mismatch for ${LIBC_TEST_TARBALL}: got ${actual_sha}, expected ${LIBC_TEST_SHA256}" >&2
    exit 1
fi

if [ ! -d "${SRC_DIR}" ]; then
    echo "==> Extracting ${LIBC_TEST_TARBALL}"
    tar -xzf "${WORK_DIR}/${LIBC_TEST_TARBALL}" -C "${WORK_DIR}"
fi

CFLAGS=(-O2 -std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -D_GNU_SOURCE
        -fno-builtin -frounding-math
        -ffunction-sections -fdata-sections -fno-stack-protector
        -Wno-all -I"${SRC_DIR}/src/common")
LDFLAGS=(-Wl,--gc-sections)

echo "==> Building libc-test common library (${VOS_ARCH})"
COMMON_OBJS=()
for src in "${SRC_DIR}/src/common"/*.c; do
    base="$(basename "${src}" .c)"
    case "${base}" in
        runtest|mtest) continue ;;
    esac
    obj="${OBJ_DIR}/common_${base}.o"
    "${VOS_CC}" "${CFLAGS[@]}" -c "${src}" -o "${obj}"
    COMMON_OBJS+=("${obj}")
done
LIBTEST="${OBJ_DIR}/libtest.a"
rm -f "${LIBTEST}"
"${AR_BIN}" rcs "${LIBTEST}" "${COMMON_OBJS[@]}"

echo "==> Building libc-test runtest (${VOS_ARCH})"
"${VOS_CC}" "${CFLAGS[@]}" "${LDFLAGS[@]}" \
    "${SRC_DIR}/src/common/runtest.c" "${LIBTEST}" -o "${OUT_DIR}/runtest"

# Build standalone tests in functional/ and regression/
# Skip DSO/dlopen-specific helper sources and tests that require shared objects
SKIP_LIST="dlopen|tls_init|tls_align|tls_local_exec|tls_get_new-dtv|tls_align_dso|tls_align_dlopen|tls_init_dlopen|dlopen_dso|dso_handle|daemon-failure|pthread_atfork-errno-clobber|syscall-sign-extend"

built=0
skipped=0
failed=0
MANIFEST="${OUT_DIR}/tests.list"
: > "${MANIFEST}"

build_suite() {
    local suite="$1"
    for src in "${SRC_DIR}/src/${suite}"/*.c; do
        local name
        name="$(basename "${src}" .c)"
        if echo "${name}" | grep -qE "^(${SKIP_LIST})$"; then
            skipped=$((skipped + 1))
            continue
        fi
        # Skip helper files that do not define main()
        if ! grep -qE '\bmain[[:space:]]*\(' "${src}"; then
            skipped=$((skipped + 1))
            continue
        fi
        local out="${OUT_DIR}/${suite}/${name}"
        if "${VOS_CC}" "${CFLAGS[@]}" "${LDFLAGS[@]}" "${src}" "${LIBTEST}" -o "${out}" 2>/dev/null; then
            echo "${suite}/${name}" >> "${MANIFEST}"
            built=$((built + 1))
        else
            failed=$((failed + 1))
        fi
    done
}

echo "==> Building libc-test functional and regression suites (${VOS_ARCH})"
build_suite functional
build_suite regression

cat > "${OUT_DIR}/run-libc-test.sh" << 'RUNNER'
#!/bin/sh
# Run musl libc-test suite on vOS and print a machine-parseable summary.
DIR="$(cd "$(dirname "$0")" && pwd)"
TIMEOUT="${LIBC_TEST_TIMEOUT:-5}"
FILTER="${1:-}"
PASS=0
FAIL=0
TOTAL=0

cd /tmp || exit 1
while IFS= read -r t <&3; do
    [ -z "$t" ] && continue
    if [ -n "$FILTER" ]; then
        case "$t" in
            *"$FILTER"*) ;;
            *) continue ;;
        esac
    fi
    TOTAL=$((TOTAL + 1))
    out=$("$DIR/runtest" -t "$TIMEOUT" "$DIR/$t" </dev/null 2>&1)
    rc=$?
    if [ "$rc" -eq 0 ] && [ -z "$out" ]; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        first=$(printf '%s\n' "$out" | head -n 1)
        printf 'FAIL %s (rc=%d): %s\n' "$t" "$rc" "$first"
    fi
done 3< "$DIR/tests.list"

printf 'LIBC_TEST_SUMMARY: %d/%d passed (%d failed)\n' "$PASS" "$TOTAL" "$FAIL"
RUNNER
chmod +x "${OUT_DIR}/run-libc-test.sh"

echo "==> libc-test (${VOS_ARCH}): built=${built} skipped=${skipped} compile_failed=${failed}"
du -sh "${OUT_DIR}"
