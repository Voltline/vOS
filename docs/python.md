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
4. `http.server.ThreadingHTTPServer` + `urllib.request.urlopen` loopback fetch.
5. `pip3 install` of a freshly built pure-Python `.whl` and importing it in a new process.
6. Harness standard libraries (`argparse`, `json`, `re`, `socket`, `tempfile`).

Results:
- **AArch64:** `python: PASS (2.9s)`, `core: PASS (3.5s)`, `gui: PASS (99.3s)`
- **RISC-V 64:** `python: PASS (27.5s)`, `core: PASS (4.9s)`, `gui: PASS (107.8s)`

### Live HTTPS check

Verified on AArch64 HVF against `/etc/ssl/certs/ca-certificates.crt`:
`urllib.request.urlopen('https://example.com')` returned HTTP `200`, `577` bytes, with
`Example Domain` present.

### CPython 3.13 `Lib/test/` run (AArch64 HVF, 1024 MiB RAM, `tmpfs`)

- **Passed (36/68 in compact subset + 13/15 `test_asyncio` sub-suites):**
  `test_builtin`, `test_set`, `test_int`, `test_statistics`, `test_random`, `test_itertools`,
  `test_functools`, `test_collections`, `test_heapq`, `test_bisect`, `test_array`, `test_struct`,
  `test_json`, `test_csv`, `test_base64`, `test_binascii`, `test_zlib`, `test_bz2`, `test_lzma`,
  `test_gzip`, `test_hashlib`, `test_hmac`, `test_secrets`, `test_sqlite3`, `test_xml_etree`,
  `test_pyexpat`, `test_httpservers`, `test_urllib`, `test_time`, `test_pathlib`, `test_glob`,
  `test_fnmatch`, `test_select`, `test_mmap`, `test_queue`, `test_dataclasses`, plus
  `test_asyncio.{test_buffered_proto,test_context,test_eager_task_factory,test_events,test_futures,test_futures2,test_locks,test_pep492,test_proactor_events,test_protocols,test_queues,test_runners,test_selector_events}`.
- **Known test-subset packaging gaps (not runtime bugs):**
  `test_grammar`, `test_opcodes`, `test_typing` (`test.typinganndata`), `test_dict`, `test_os`
  (`test.mapping_tests`), `test_list` (`test.list_tests`), `test_str`, `test_bytes`
  (`test.string_tests`), `test_fractions` (`test/mathdata/`), `test_tarfile` (`archivetestdata/`),
  `test_urllib2` (`test.test_http_cookiejar`), `test_threading` (`test.lock_tests`), `test_import`
  (`test.test_importlib`), `test_argparse` (`test.test_tools`), `test_pickle` (`test.pickletester`),
  and `test_ssl` (when `test.ssl_servers` was omitted in the first run).
- **Known vOS kernel / environment gaps surfaced by CPython tests:**
  - Unimplemented Linux syscalls logged during `test_os` / `test_posix`: `452` (`fchmodat2`),
    `281` (`execveat`), `223` (`fadvise64`), `47` (`fallocate`), `69` (`preadv`), `286` (`preadv2`),
    `70` (`pwritev`).
  - `test_asyncio.test_base_events`: `socket.getaddrinfo` service-name lookup fails because
    `/etc/services` is not yet installed.
  - `test_asyncio.test_sendfile` and `test_socket.testWithTimeout`: `_sendfile_use_sendfile` times out.
  - `test_fcntl`: returns `EINVAL` for an unimplemented `fcntl` operation.
  - `test_shutil`: hits `ENOMEM` on a large copy buffer test.
  - Partial failures to follow up in later phases: `test_float`, `test_cmath`, `test_math`,
    `test_decimal`, `test_datetime`, `test_zoneinfo`, `test_re`, `test_zipfile`, `test_ctypes`,
    `test_io`, `test_tempfile`, `test_posix`, `test_subprocess`, `test_unittest`, `test_logging`.
