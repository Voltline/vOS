# Python 3.13 and Base Libraries (Phase 32)

vOS ships CPython 3.13.11 dynamically linked against musl (`/lib/ld-musl-<arch>.so.1`) with
shared `.so` extension modules in `/usr/lib/python3.13/lib-dynload/`, a pinned Mozilla CA bundle,
and `pip3` for installing pure-Python packages.

## Installed libraries and versions

All source tarballs are downloaded by `toolchain/build_*.sh` and verified by SHA-256. Static
libraries are built with `-fPIC` into `${VOS_SYSROOT}/usr` so both static binaries and shared
`.so` Python extensions can link them cleanly.

| Component | Version | Script | Output |
| --- | --- | --- | --- |
| zlib | 1.3.1 | `toolchain/build_zlib.sh` | `libz.a`, `zlib.h`, `zconf.h`, `zlib.pc` |
| bzip2 | 1.0.8 | `toolchain/build_bzip2.sh` | `libbz2.a`, `bzlib.h` |
| xz / liblzma | 5.6.3 | `toolchain/build_xz.sh` | `liblzma.a`, `lzma.h`, `liblzma.pc` |
| libffi | 3.4.6 | `toolchain/build_libffi.sh` | `libffi.a`, `ffi.h`, `libffi.pc` |
| expat | 2.6.4 | `toolchain/build_expat.sh` | `libexpat.a`, `expat.h`, `expat.pc` |
| SQLite | 3.47.2 | `toolchain/build_sqlite.sh` | `libsqlite3.a`, `sqlite3.h`, `sqlite3.pc` |
| OpenSSL | 3.4.0 | `toolchain/build_openssl.sh` | `libssl.a`, `libcrypto.a`, `openssl/*.h`, `.pc` |
| Mozilla CA bundle | 2024-12-31 | `toolchain/build_ca_certs.sh` | `/etc/ssl/certs/ca-certificates.crt` (`/etc/ssl/cert.pem` symlink) |
| CPython + pip | 3.13.11 | `toolchain/build_python.sh` | `/usr/bin/python3.13`, `python3`, `python`, `pip3`, `pip` |

## Dynamic linking and footprint

- `toolchain/vos-cc-dyn` compiles PIE executables against `/lib/ld-musl-<arch>.so.1` and links
  shared `.so` modules via LLD.
- `toolchain/build_python.sh` supports `PYTHON_STATIC=1` for static bring-up (30 MB on AArch64)
  and defaults to the dynamic build with 56 shared `.so` extension modules (`_ssl`, `_hashlib`,
  `_sqlite3`, `_ctypes`, `_bz2`, `_lzma`, `zlib`, `pyexpat`, `_elementtree`, `_socket`, `_asyncio`,
  `_zoneinfo`, `_decimal`, `unicodedata`, etc.).
- Runtime image size: **35 MB** on AArch64, **33 MB** on RISC-V 64. Total AArch64 `disk-gemini.img`
  usage is **424 of 512 MiB** (7618 inodes).
- Disabled optional modules: `_curses` and `_curses_panel` (header mismatch for `setupterm`).
- `Lib/test/` is staged separately under `build/<arch>/python-test/test` (32 MB) so normal disk
  images stay compact.
- `pip3` is unpacked from CPython's bundled pure-Python wheel in `Lib/ensurepip/_bundled/`.

## Verification

### Smoke group (`tests/smoke.py ... python`)

Covers:
1. `python3 --version` (3.13.x).
2. Real `.so` extension loading (`_ssl`, `_sqlite3`, `_ctypes`) and round-trips for `zlib`, `bz2`,
   `lzma`, `sqlite3`, `xml.etree.ElementTree`, `hashlib`, and `ctypes.CDLL(None).strlen`.
3. Wall clock check (`datetime.now(timezone.utc).year >= 2026`) and default OpenSSL CA store
   (`>= 100` root CAs loaded from `/etc/ssl/certs/ca-certificates.crt`).
4. `/etc/services` (`socket.getservbyname('https', 'tcp') == 443`) and `/etc/protocols`
   (`socket.getprotobyname('tcp') == 6`).
5. Syscall round-trip checks for `os.posix_fallocate`, `os.posix_fadvise`, `os.pwritev`, and
   `os.preadv`.
6. `http.server.ThreadingHTTPServer` + `urllib.request.urlopen` loopback fetch.
7. `pip3 install` of a freshly built pure-Python `.whl` and importing it in a new process.
8. Harness standard libraries (`argparse`, `json`, `re`, `socket`, `tempfile`).
9. Host-side QEMU port-forward check: `python3 -m http.server 8000` inside the guest fetched from
   the host via `hostfwd=tcp:127.0.0.1:<free_port>-:8000`.

Results (Track H4 #2):
- **AArch64:** `python: PASS (2.7s)`, `core: PASS (3.4s)`, `posix: PASS (1.8s)`, `gui: PASS (98.9s)`,
  `sanitize: PASS (1.9s)`, `kasan: PASS (1.7s)`
- **RISC-V 64:** `python: PASS (28.8s)`, `core: PASS (6.2s)`, `posix: PASS (2.6s)`, `gui: PASS (104.7s)`,
  `sanitize: PASS (4.3s)`, `kasan: PASS (3.3s)`
- Note: the `fs` smoke group hit a pre-existing `/tmp` `t_unlinked:115` mismatch (`tmpfs_statfs`
  reports `pmm_free_pages() - TMPFS_RESERVE_PAGES`, which shifts when background services allocate
  pages during `fs_test`; `/home` passed all 12/12 on both arches).

### Live HTTPS check

Verified on AArch64 HVF against `/etc/ssl/certs/ca-certificates.crt`:
`urllib.request.urlopen('https://example.com')` returned HTTP `200`, `577` bytes, with
`Example Domain` present.

### Kernel and environment fixes (Track H4 #2)

- **Linux syscalls added (`kernel/include/syscall.h`, `kernel/core/syscall.c`):**
  - `47` `fallocate` (mode `0` extends via `vfs_truncate`; other modes return `-EOPNOTSUPP`).
  - `69` `preadv`, `70` `pwritev`, `286` `preadv2`, `287` `pwritev2` (positioned vectored I/O;
    `offset == -1` on `v2` delegates to `readv`/`writev`).
  - `223` `fadvise64` (validates fd/type/len/advice, returns `0`).
  - `452` `fchmodat2` (delegates to `set_attr_at`; `AT_SYMLINK_NOFOLLOW` returns `-EOPNOTSUPP`).
  - `281` `execveat` (supports `AT_FDCWD` / absolute path with `flags == 0`; relative `dirfd` and
    `AT_EMPTY_PATH` return `-ENOSYS` pending a vnode-based `execve_depth()`).
- **Network databases:** Added `user/etc/services` and `user/etc/protocols`.
- **Loopback `sendfile` / `POLLOUT` timeout (`kernel/net/net.c`):** Added loopback peer wakeup in
  `net_recv()` and `poll_register()` on the loopback peer in `sock_vnode_poll()`, unblocking
  `test_asyncio.test_sendfile` and `test_socket.testWithTimeout`. Also guarded `sys_sendfile()`
  against `count == 0`.

### CPython 3.13 `Lib/test/` run (AArch64 HVF, 1024 MiB RAM, full `test/` on `tmpfs`)

Running with the full 506-entry `build/aarch64/python-test/test` tree (all helper packages and
test data unpacked into `/tmp/pyt` on `tmpfs`) raised the pass rate to **66 / 85** (up from
49 / 83 in Phase 32b):

- **Newly passing (17+ suites):** `test_grammar`, `test_opcodes`, `test_typing`, `test_dict`,
  `test_list`, `test_str`, `test_fractions`, `test_urllib2`, `test_argparse`, `test_pickle`,
  `test_float`, `test_cmath`, `test_math`, `test_decimal`, `test_datetime`, `test_zipfile`,
  `test_tempfile`, `test_asyncio.test_base_events`, and `test_asyncio.test_sendfile`.
- **Remaining 19 failures (categorized):**
  - **Missing optional CPython test-CAPI extensions / host libs:** `test_bytes`
    (`_testlimitedcapi`), `test_import` (`_testsinglephase`), `test_ctypes` (probes OpenGL libs).
  - **Few isolated subtests in large suites:** `test_json` (1/194 error), `test_os` (2/366
    failures), `test_ssl` (2/190 failures), `test_re` (2/165 failures), `test_io` (2/660
    failures), `test_posix` (2/171 errors), `test_unittest` (1/952 failure), `test_logging`
    (1/266 error), `test_fcntl` (1/12 error), `test_asyncio.test_events` (1/261 error),
    `test_threading` (task completion check).
  - **Known kernel / packaging gaps for later phases:** `test_zoneinfo` (103/252 errors, zoneinfo
    subset / symlink layout), `test_tarfile` (29/643 errors), `test_shutil` (5/207 errors, large
    buffer `ENOMEM`), `test_socket` (completed in 28.4s without timeout; 21/740 failures, 3
    errors, 243 skipped), and `test_subprocess` (timed out within 45s test window).
