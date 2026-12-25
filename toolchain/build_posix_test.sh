#!/bin/bash
# FILE: toolchain/build_posix_test.sh
# Cross-compile the Open POSIX Test Suite (1.5.2) core kernel/POSIX conformance
# tests dynamically for vOS (VOS_ARCH: riscv64 or aarch64).

set -euo pipefail

OPTS_VERSION="1.5.2"
OPTS_TARBALL="posixtestsuite-${OPTS_VERSION}.tar.gz"
OPTS_SHA256="15a2185672127cba851d35ec9d538ff6148defdbb75f99c7e9c50aeba0f94757"
OPTS_URL="https://downloads.sourceforge.net/project/posixtest/posixtest/posixtestsuite-${OPTS_VERSION}/${OPTS_TARBALL}"

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
source "${ROOT_DIR}/toolchain/arch.sh"

WORK_DIR="${ROOT_DIR}/build/third_party"
SRC_DIR="${WORK_DIR}/posixtestsuite-${OPTS_VERSION}"
OUT_DIR="${VOS_OUT}/posix-test"
SHARED_LIBS="${VOS_OUT}/shared-libs"
LDSO="/lib/ld-musl-${VOS_ARCH}.so.1"

if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
else
    LLVM_BIN="$(dirname "$(command -v clang)")"
fi
if [ -x /opt/homebrew/opt/lld/bin/ld.lld ]; then
    LLD_BIN="/opt/homebrew/opt/lld/bin/ld.lld"
else
    LLD_BIN="${LLVM_BIN}/ld.lld"
fi
CLANG="${LLVM_BIN}/clang"

mkdir -p "${WORK_DIR}" "${OUT_DIR}"

if [ ! -f "${WORK_DIR}/${OPTS_TARBALL}" ]; then
    echo "==> Downloading ${OPTS_URL}"
    curl -fL --retry 2 -o "${WORK_DIR}/${OPTS_TARBALL}.tmp" "${OPTS_URL}"
    mv "${WORK_DIR}/${OPTS_TARBALL}.tmp" "${WORK_DIR}/${OPTS_TARBALL}"
fi

actual_sha="$(shasum -a 256 "${WORK_DIR}/${OPTS_TARBALL}" | awk '{print $1}')"
if [ "${actual_sha}" != "${OPTS_SHA256}" ]; then
    echo "Error: SHA-256 mismatch for ${OPTS_TARBALL}: got ${actual_sha}, expected ${OPTS_SHA256}" >&2
    exit 1
fi

if [ ! -d "${SRC_DIR}" ]; then
    echo "==> Extracting ${OPTS_TARBALL}"
    mkdir -p "${SRC_DIR}"
    tar -xzf "${WORK_DIR}/${OPTS_TARBALL}" -C "${SRC_DIR}" --strip-components=1
fi

# Core POSIX conformance areas exercising kernel syscalls and pthreads
SUITES=(
    fork getpid kill killpg raise
    sigpending sigprocmask sigsuspend sigwait sigtimedwait sigqueue
    mmap munmap mprotect msync
    clock_gettime clock_getres clock_nanosleep nanosleep
    timer_create timer_settime timer_gettime timer_delete
    mq_open mq_send mq_receive mq_close mq_unlink mq_getattr mq_setattr
    sem_init sem_wait sem_post sem_trywait sem_timedwait sem_destroy
    pthread_mutex_lock pthread_mutex_unlock pthread_mutex_trylock
    pthread_cond_signal pthread_cond_broadcast
    pthread_rwlock_rdlock pthread_rwlock_wrlock
    pthread_barrier_wait pthread_once pthread_key_create
)

# Gather all standalone executable C tests ([0-9]*-[0-9]*.c, excluding buildonly/speculative)
WORK_LIST="${OUT_DIR}/.compile.list"
: > "${WORK_LIST}"
for s in "${SUITES[@]}"; do
    dir="${SRC_DIR}/conformance/interfaces/${s}"
    [ -d "${dir}" ] || continue
    mkdir -p "${OUT_DIR}/${s}"
    for src in "${dir}"/[0-9]*-[0-9]*.c; do
        [ -f "${src}" ] || continue
        case "$(basename "${src}")" in
            *-buildonly.c|speculative*) continue ;;
        esac
        if grep -qE '\bmain[[:space:]]*\(' "${src}"; then
            echo "${s}/$(basename "${src}" .c)" >> "${WORK_LIST}"
        fi
    done
done

NPROC="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
echo "==> Building Open POSIX Test Suite (${VOS_ARCH}, $(wc -l < "${WORK_LIST}" | tr -d ' ') candidates, -j${NPROC})"

export CLANG LLD_BIN LDSO SHARED_LIBS SRC_DIR OUT_DIR VOS_SYSROOT VOS_TRIPLE
export VOS_ARCH_FLAGS_STR="${VOS_ARCH_FLAGS[*]}"

compile_one() {
    local rel="$1"
    local src="${SRC_DIR}/conformance/interfaces/${rel}.c"
    local out="${OUT_DIR}/${rel}"
    # shellcheck disable=SC2086
    "${CLANG}" --target="${VOS_TRIPLE}" ${VOS_ARCH_FLAGS_STR} \
        -O2 -fno-stack-protector -fno-builtin -Wno-all \
        -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 \
        -nostdinc -isystem "${VOS_SYSROOT}/usr/include" \
        -I"${SRC_DIR}/include" \
        --ld-path="${LLD_BIN}" -nostdlib \
        -fPIE -pie -Wl,--dynamic-linker="${LDSO}" \
        "${VOS_SYSROOT}/usr/lib/Scrt1.o" "${VOS_SYSROOT}/usr/lib/crti.o" \
        "${src}" \
        -L"${SHARED_LIBS}" -lc "${VOS_SYSROOT}/usr/lib/libclang_rt.builtins.a" \
        "${VOS_SYSROOT}/usr/lib/crtn.o" \
        -o "${out}" 2>/dev/null || rm -f "${out}"
}
export -f compile_one

xargs -P "${NPROC}" -I {} bash -c 'compile_one "$@"' _ {} < "${WORK_LIST}"

MANIFEST="${OUT_DIR}/tests.list"
: > "${MANIFEST}"
built=0
while IFS= read -r rel; do
    if [ -x "${OUT_DIR}/${rel}" ]; then
        echo "${rel}" >> "${MANIFEST}"
        built=$((built + 1))
    fi
done < "${WORK_LIST}"
rm -f "${WORK_LIST}"

cat > "${OUT_DIR}/run-posix-test.sh" << 'RUNNER'
#!/bin/sh
# Run Open POSIX Test Suite conformance tests on vOS.
# Exit codes: 0=PASS, 1=FAIL, 2=UNRESOLVED, 4=UNSUPPORTED, 5=UNTESTED.
DIR="$(cd "$(dirname "$0")" && pwd)"
RUNTEST="/usr/vos/libc-test/runtest"
TIMEOUT="${OPTS_TIMEOUT:-6}"
FILTER="${1:-}"
PASS=0
FAIL=0
UNSUP=0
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
    "$RUNTEST" -t "$TIMEOUT" "$DIR/$t" </dev/null >/tmp/opts.one 2>&1
    rc=$?
    if [ "$rc" -eq 0 ]; then
        PASS=$((PASS + 1))
    elif grep -qE '\[status (4|5)\]' /tmp/opts.one; then
        UNSUP=$((UNSUP + 1))
    else
        FAIL=$((FAIL + 1))
        printf 'OPTS_FAIL %s (rc=%d)\n' "$t" "$rc"
    fi
done 3< "$DIR/tests.list"

RUN=$((TOTAL - UNSUP))
printf 'OPTS_SUMMARY: %d/%d passed (%d failed, %d unsupported/untested, %d total)\n' \
    "$PASS" "$RUN" "$FAIL" "$UNSUP" "$TOTAL"
RUNNER
chmod +x "${OUT_DIR}/run-posix-test.sh"

echo "==> Open POSIX Test Suite (${VOS_ARCH}): built=${built}"
du -sh "${OUT_DIR}"
