#!/usr/bin/env python3
# FILE: toolchain/zip_fetch.py
# Fetches some members of a zip archive on an HTTP server that serves byte ranges, without
# downloading the rest: reads the central directory from the end of the file, then each
# member's local header and data. Members are named by the end of their path; each is written
# under OUT_DIR by its file name. The caller checks the files' SHA-256.
#
#   zip_fetch.py URL OUT_DIR MEMBER...

import struct
import sys
import time
import urllib.error
import urllib.request
import zlib

UA = {"User-Agent": "vos-build"}


def open_url(req):
    # Tried up to five times: a TLS handshake or a read can fail once and work the next time
    for attempt in range(5):
        try:
            return urllib.request.urlopen(req, timeout=60)
        except (urllib.error.URLError, OSError) as e:
            if attempt == 4:
                raise SystemExit(f"zip_fetch: {req.full_url}: {e}")
            time.sleep(2)


def get(url, first, last):
    req = urllib.request.Request(url, headers=dict(UA, Range=f"bytes={first}-{last}"))
    with open_url(req) as r:
        if r.status != 206:
            raise SystemExit(f"zip_fetch: {url} does not serve byte ranges")
        return r.read()


def main():
    if len(sys.argv) < 4:
        raise SystemExit("usage: zip_fetch.py URL OUT_DIR MEMBER...")
    url, out, want = sys.argv[1], sys.argv[2], sys.argv[3:]
    req = urllib.request.Request(url, headers=dict(UA, Range="bytes=0-0"))
    with open_url(req) as r:
        size = int(r.headers["Content-Range"].split("/")[1])
    tail = get(url, max(0, size - 65558), size - 1)
    end = tail.rfind(b"PK\x05\x06")
    if end < 0:
        raise SystemExit("zip_fetch: no end of central directory")
    cd_size, cd_off = struct.unpack("<II", tail[end + 12:end + 20])
    cd = get(url, cd_off, cd_off + cd_size - 1)
    found = set()
    p = 0
    while p + 46 <= len(cd) and cd[p:p + 4] == b"PK\x01\x02":
        method, csize, nlen, xlen, clen, off = struct.unpack("<H8xI4xHHH8xI", cd[p + 10:p + 46])
        name = cd[p + 46:p + 46 + nlen].decode("utf-8", "replace")
        p += 46 + nlen + xlen + clen
        hit = [w for w in want if name.endswith("/" + w) or name == w]
        if not hit or "__MACOSX" in name:
            continue
        head = get(url, off, off + 29)
        lnlen, lxlen = struct.unpack("<HH", head[26:30])
        start = off + 30 + lnlen + lxlen
        data = get(url, start, start + csize - 1) if csize else b""
        if method == 8:
            data = zlib.decompress(data, -15)
        elif method != 0:
            raise SystemExit(f"zip_fetch: {name}: compression method {method}")
        with open(f"{out}/{name.rsplit('/', 1)[-1]}", "wb") as f:
            f.write(data)
        found.update(hit)
    missing = [w for w in want if w not in found]
    if missing:
        raise SystemExit("zip_fetch: not in the archive: " + " ".join(missing))


main()
