#!/usr/bin/env python3
"""Generate minimal valid TZif version 2 files with POSIX TZ footers for vOS.

musl libc reads TZif v2 files and applies the trailing POSIX TZ string directly,
including standard/daylight offsets and DST transition rules.
"""

import argparse
import os
import re
import struct

# Name -> POSIX TZ rule string (standard offset sign follows POSIX: negative = east of UTC).
ZONES = {
    "UTC": "UTC0",
    "Etc/UTC": "UTC0",
    "Asia/Shanghai": "CST-8",
    "Asia/Tokyo": "JST-9",
    "Asia/Seoul": "KST-9",
    "Asia/Singapore": "<+08>-8",
    "Asia/Hong_Kong": "HKT-8",
    "Asia/Kolkata": "IST-5:30",
    "Asia/Dubai": "<+04>-4",
    "Europe/London": "GMT0BST,M3.5.0/1,M10.5.0",
    "Europe/Berlin": "CET-1CEST,M3.5.0,M10.5.0/3",
    "Europe/Paris": "CET-1CEST,M3.5.0,M10.5.0/3",
    "Europe/Moscow": "MSK-3",
    "America/New_York": "EST5EDT,M3.2.0,M11.1.0",
    "America/Chicago": "CST6CDT,M3.2.0,M11.1.0",
    "America/Denver": "MST7MDT,M3.2.0,M11.1.0",
    "America/Los_Angeles": "PST8PDT,M3.2.0,M11.1.0",
    "America/Sao_Paulo": "<-03>3",
    "Australia/Sydney": "AEST-10AEDT,M10.1.0,M4.1.0/3",
    "Pacific/Auckland": "NZST-12NZDT,M9.5.0,M4.1.0/3",
}


_STD_RE = re.compile(r"^(?:<([^>]+)>|([A-Za-z]+))([+-]?)(\d{1,2})(?::(\d{2}))?(?::(\d{2}))?")


def _parse_std_ttinfo(posix_tz: str) -> tuple[int, bytes]:
    """Parse standard-time UTC offset (seconds east of UTC) and NUL-terminated abbrev."""
    m = _STD_RE.match(posix_tz)
    if not m:
        raise ValueError(f"cannot parse POSIX TZ string: {posix_tz!r}")
    abbr = m.group(1) or m.group(2)
    sign = m.group(3)
    hours = int(m.group(4))
    minutes = int(m.group(5) or 0)
    seconds = int(m.group(6) or 0)
    mag = hours * 3600 + minutes * 60 + seconds
    # POSIX offset is west of UTC (negative = east); TZif tt_utoff is east of UTC.
    utoff = mag if sign == "-" else -mag
    return utoff, abbr.encode("ascii") + b"\x00"


def make_tzif_v2(posix_tz: str) -> bytes:
    """Build a minimal valid TZif v2 file with 1 standard ttinfo and a POSIX TZ footer.

    RFC 8536 requires tzh_typecnt >= 1; musl rejects TZif v2 files with zero ttinfo entries.
    """
    utoff, abbr = _parse_std_ttinfo(posix_tz)
    ttinfo = struct.pack(">iBB", utoff, 0, 0)
    block = ttinfo + abbr
    counts = struct.pack(">6I", 0, 0, 0, 0, 1, len(abbr))
    hdr_v1 = b"TZif2" + b"\x00" * 15 + counts
    hdr_v2 = b"TZif2" + b"\x00" * 15 + counts
    footer = f"\n{posix_tz}\n".encode("ascii")
    return hdr_v1 + block + hdr_v2 + block + footer


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-o", "--out", default="build/zoneinfo", help="output directory")
    args = parser.parse_args()

    for zone, posix in ZONES.items():
        path = os.path.join(args.out, zone)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(make_tzif_v2(posix))

    print(f"Generated {len(ZONES)} TZif v2 timezone files in {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
