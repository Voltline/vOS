#!/bin/bash
# FILE: toolchain/build_posix_test.sh
# Cross-compile the whole conformance part of the Open POSIX Test Suite for vOS (VOS_ARCH:
# riscv64 or aarch64): every test under conformance/interfaces, conformance/definitions and
# conformance/behavior, from the copy the Linux Test Project maintains (the 2005 1.5.2 release
# has many test bugs that LTP has fixed since). Tests are dynamically linked against musl.
#
# The tree goes to <out>/posix-test laid out as the suite is (interfaces/mmap/1-1, ...), with
# t0 (the suite's timeout runner) and run-posix-test.sh. "-buildonly" tests only check that a
# header declares what POSIX requires; they pass if they compile, which is decided here and
# written to buildonly.results.

set -euo pipefail

LTP_VERSION="20260930"
LTP_TARBALL="ltp-${LTP_VERSION}.tar.gz"
LTP_SHA256="b2f8a212fe7a344ab5665af4c7adab2ddc74313ff8d7b57d4c4c5d2fc29c8354"
LTP_URL="https://github.com/linux-test-project/ltp/archive/refs/tags/${LTP_VERSION}.tar.gz"

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"

WORK_DIR="${ROOT_DIR}/build/third_party"
SRC_DIR="${WORK_DIR}/openposix-ltp-${LTP_VERSION}"
OBJ_DIR="${WORK_DIR}/openposix-obj-${VOS_TAG}"
OUT_DIR="${VOS_OUT}/posix-test"
VOS_CC_DYN="${ROOT_DIR}/toolchain/vos-cc-dyn"
NPROC="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

unset CPPFLAGS LDFLAGS CFLAGS CXXFLAGS
mkdir -p "${WORK_DIR}"

if [ ! -d "${SRC_DIR}" ]; then
    if [ ! -f "${WORK_DIR}/${LTP_TARBALL}" ]; then
        echo "==> Downloading ${LTP_URL}"
        curl -fL --retry 2 -o "${WORK_DIR}/${LTP_TARBALL}.tmp" "${LTP_URL}"
        mv "${WORK_DIR}/${LTP_TARBALL}.tmp" "${WORK_DIR}/${LTP_TARBALL}"
    fi
    actual_sha="$(vos_sha256_of "${WORK_DIR}/${LTP_TARBALL}")"
    if [ "${actual_sha}" != "${LTP_SHA256}" ]; then
        echo "Error: SHA-256 mismatch for ${LTP_TARBALL}: got ${actual_sha}, expected ${LTP_SHA256}" >&2
        exit 1
    fi
    echo "==> Extracting the Open POSIX Test Suite from ${LTP_TARBALL}"
    tmp="$(mktemp -d "${WORK_DIR}/openposix-x.XXXXXX")"
    tar -xzf "${WORK_DIR}/${LTP_TARBALL}" -C "${tmp}" "ltp-${LTP_VERSION}/testcases/open_posix_testsuite"
    mv "${tmp}/ltp-${LTP_VERSION}/testcases/open_posix_testsuite" "${SRC_DIR}"
    rm -rf "${tmp}"
fi

export VOS_ARCH VOS_SYSROOT
rm -rf "${OBJ_DIR}" "${OUT_DIR}"
mkdir -p "${OBJ_DIR}" "${OUT_DIR}"

# The suite's flags (include/mk/config.mk.in and scripts/generate-makefiles.sh)
# GCC, which the suite is written for, only warns about mismatched function pointer types
# (definitions/aio_h/4-1 leaves a restrict out of lio_listio's type); clang makes it an error.
BASE_CFLAGS="-std=c99 -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Wall -Wno-unused-command-line-argument -Wno-error=incompatible-function-pointer-types -I${SRC_DIR}/include"

echo "==> Building libcommon.a and t0 (${VOS_ARCH})"
"${VOS_CC_DYN}" ${BASE_CFLAGS} -O2 -c "${SRC_DIR}/lib/common.c" -o "${OBJ_DIR}/common.o"
"${VOS_AR}" rc "${OBJ_DIR}/libcommon.a" "${OBJ_DIR}/common.o"
"${VOS_RANLIB}" "${OBJ_DIR}/libcommon.a"
"${VOS_CC_DYN}" ${BASE_CFLAGS} -O2 "${SRC_DIR}/tools/t0.c" -o "${OUT_DIR}/t0"

# Every test: conformance/<area>/.../<N>-<M>[-buildonly].c and <N>-<M>.sh
WORK_LIST="${OBJ_DIR}/compile.list"
(cd "${SRC_DIR}/conformance" && find interfaces definitions behavior -name '[0-9]*-[0-9]*.c' | sort) > "${WORK_LIST}"
echo "==> Building the Open POSIX Test Suite (${VOS_ARCH}, $(wc -l < "${WORK_LIST}" | tr -d ' ') sources, -j${NPROC})"

export SRC_DIR OBJ_DIR OUT_DIR VOS_CC_DYN BASE_CFLAGS
compile_one() {
    local rel="$1"
    local src="${SRC_DIR}/conformance/${rel}"
    local dir name extra_cflags="" extra_libs=""
    dir="$(dirname "${rel}")"
    name="$(basename "${rel}" .c)"
    mkdir -p "${OUT_DIR}/${dir}" "${OBJ_DIR}/${dir}"
    # Per-directory additions; CFLAGS files may hold a shell snippet that probes the compiler
    if [ -f "${SRC_DIR}/conformance/${dir}/CFLAGS" ]; then
        extra_cflags="$(CC="${VOS_CC_DYN}" sh -c "echo $(sed 's/\$(CC)/$CC/g' "${SRC_DIR}/conformance/${dir}/CFLAGS")" 2>/dev/null || true)"
    fi
    [ -f "${SRC_DIR}/conformance/${dir}/LDLIBS" ] && extra_libs="$(cat "${SRC_DIR}/conformance/${dir}/LDLIBS")"
    local flags="${BASE_CFLAGS} -I${SRC_DIR}/conformance/${dir} ${extra_cflags}"
    local log="${OBJ_DIR}/${dir}/${name}.log"
    case "${name}" in
        *-buildonly)
            # shellcheck disable=SC2086
            if "${VOS_CC_DYN}" ${flags} -c "${src}" -o "${OBJ_DIR}/${dir}/${name}.o" > "${log}" 2>&1; then
                echo "${dir}/${name} PASS" > "${OBJ_DIR}/${dir}/${name}.result"
            else
                echo "${dir}/${name} FAIL" > "${OBJ_DIR}/${dir}/${name}.result"
            fi
            ;;
        *)
            # shellcheck disable=SC2086
            if ! "${VOS_CC_DYN}" ${flags} -O2 "${src}" -o "${OUT_DIR}/${dir}/${name}" \
                -L"${OBJ_DIR}" -lcommon ${extra_libs} > "${log}" 2>&1; then
                rm -f "${OUT_DIR}/${dir}/${name}"
                echo "${dir}/${name} BUILDFAIL" > "${OBJ_DIR}/${dir}/${name}.result"
            fi
            [ -f "${SRC_DIR}/conformance/${dir}/${name}.args" ] && cp "${SRC_DIR}/conformance/${dir}/${name}.args" "${OUT_DIR}/${dir}/"
            ;;
    esac
    return 0
}
export -f compile_one
cd "${OBJ_DIR}"
xargs -P "${NPROC}" -I {} bash -c 'compile_one "$@"' _ {} < "${WORK_LIST}"

# Shell tests (they document assertions covered elsewhere and exit 0)
(cd "${SRC_DIR}/conformance" && find interfaces definitions behavior -name '[0-9]*-[0-9]*.sh') | while IFS= read -r rel; do
    mkdir -p "${OUT_DIR}/$(dirname "${rel}")"
    cp "${SRC_DIR}/conformance/${rel}" "${OUT_DIR}/${rel}"
    chmod +x "${OUT_DIR}/${rel}"
done

# Results of the compile-only tests and the list of tests that failed to build
find "${OBJ_DIR}" -name '*.result' -exec cat {} + | sort > "${OBJ_DIR}/all.results"
grep -E -- '-buildonly (PASS|FAIL)$' "${OBJ_DIR}/all.results" > "${OUT_DIR}/buildonly.results" || true
grep -E ' BUILDFAIL$' "${OBJ_DIR}/all.results" | sed 's/ BUILDFAIL$//' > "${OUT_DIR}/build-failed.list" || true
for f in $(sed 's/ BUILDFAIL$//' "${OUT_DIR}/build-failed.list"); do
    { echo "== ${f}"; head -n 20 "${OBJ_DIR}/${f}.log"; } >> "${OUT_DIR}/build-failed.log"
done
for f in $(grep -E -- '-buildonly FAIL$' "${OUT_DIR}/buildonly.results" | sed 's/ FAIL$//'); do
    { echo "== ${f}"; head -n 20 "${OBJ_DIR}/${f}.log"; } >> "${OUT_DIR}/build-failed.log"
done

# Runnable tests, in order
(cd "${OUT_DIR}" && find interfaces definitions behavior -type f ! -name '*.args' 2>/dev/null | sort) > "${OUT_DIR}/tests.list"

# Results expected not to pass, with the reason (see the file's comments)
grep -v '^#' "${ROOT_DIR}/toolchain/posix-test-expected.txt" | grep -v '^$' > "${OUT_DIR}/expected.list"

cat > "${OUT_DIR}/run-posix-test.sh" << 'RUNNER'
#!/bin/sh
# Run the Open POSIX Test Suite on vOS the way the suite's run-tests.sh does: each test from its
# own directory under t0 with a timeout. Prints a RESULT line for every test that does not pass,
# then a summary. Exit codes: 0 PASS, 1 FAIL, 2 UNRESOLVED, 4 UNSUPPORTED, 5 UNTESTED,
# 142 timed out (HUNG), other values above 128 a signal. A result listed in expected.list is
# marked EXPECTED with its reason; OPTS_UNEXPECTED counts the others.
# Argument: an optional substring that test paths must contain.
DIR="$(cd "$(dirname "$0")" && pwd)"
TIMEOUT="${OPTS_TIMEOUT:-300}" # Same default as the suite's own runner
FILTER="${1:-}"
PASS=0; FAIL=0; UNRES=0; UNSUP=0; UNTEST=0; HUNG=0; SIG=0; TOTAL=0; UNEXPECTED=0
LOG="${OPTS_LOG:-/tmp/opts.log}"
: > "$LOG"

# Compile-only tests were decided when the suite was built
while read -r t r; do
    if [ -n "$FILTER" ]; then case "$t" in *"$FILTER"*) ;; *) continue ;; esac; fi
    TOTAL=$((TOTAL + 1))
    if [ "$r" = PASS ]; then PASS=$((PASS + 1)); else FAIL=$((FAIL + 1)); UNEXPECTED=$((UNEXPECTED + 1)); echo "RESULT $t FAILED (does not compile)"; fi
done < "$DIR/buildonly.results"

while IFS= read -r t <&3; do
    [ -z "$t" ] && continue
    if [ -n "$FILTER" ]; then case "$t" in *"$FILTER"*) ;; *) continue ;; esac; fi
    TOTAL=$((TOTAL + 1))
    d="$DIR/$(dirname "$t")"; n="$(basename "$t")"; args=""
    [ -f "$d/${n%.*}.args" ] && args="$(cat "$d/${n%.*}.args")"
    out=$(cd "$d" && "$DIR/t0" "$TIMEOUT" "./$n" $args </dev/null 2>&1)
    rc=$?
    case "$rc" in
        0) PASS=$((PASS + 1)); continue ;;
        1) FAIL=$((FAIL + 1)); msg=FAILED ;;
        2) UNRES=$((UNRES + 1)); msg=UNRESOLVED ;;
        4) UNSUP=$((UNSUP + 1)); msg=UNSUPPORTED ;;
        5) UNTEST=$((UNTEST + 1)); msg=UNTESTED ;;
        142) HUNG=$((HUNG + 1)); msg=HUNG ;;
        *) if [ "$rc" -gt 128 ]; then SIG=$((SIG + 1)); msg="SIGNALED $((rc - 128))"; else FAIL=$((FAIL + 1)); msg="EXITED $rc"; fi ;;
    esac
    first=$(printf '%s\n' "$out" | grep -v '^$' | tail -n 1 | cut -c1-200)
    why=$(grep "^$t " "$DIR/expected.list" | cut -d' ' -f2-)
    if [ -n "$why" ]; then
        msg="$msg EXPECTED ($why)"
    else
        UNEXPECTED=$((UNEXPECTED + 1))
    fi
    echo "RESULT $t $msg: $first"
    { echo "== $t $msg"; printf '%s\n' "$out" | head -n 60; } >> "$LOG"
done 3< "$DIR/tests.list"

printf 'OPTS_SUMMARY: %d/%d passed (%d failed, %d unresolved, %d unsupported, %d untested, %d hung, %d signaled)\n' \
    "$PASS" "$TOTAL" "$FAIL" "$UNRES" "$UNSUP" "$UNTEST" "$HUNG" "$SIG"
echo "OPTS_UNEXPECTED: $UNEXPECTED"
RUNNER
chmod +x "${OUT_DIR}/run-posix-test.sh"

echo "==> Open POSIX Test Suite (${VOS_ARCH}): $(wc -l < "${OUT_DIR}/tests.list" | tr -d ' ') runnable, $(wc -l < "${OUT_DIR}/buildonly.results" | tr -d ' ') compile-only, $(wc -l < "${OUT_DIR}/build-failed.list" | tr -d ' ') failed to build"
du -sh "${OUT_DIR}"
