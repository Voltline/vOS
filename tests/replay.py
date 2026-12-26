#!/usr/bin/env python3
"""Replays a boot that tests/smoke.py recorded (VOS_RECORD=DIR).

    python3 tests/replay.py DIR/GROUP-bootN [--gdb PORT] [--timeout SECONDS]

QEMU runs the same machine from the same disk (PREFIX.img, copied first) and feeds it the
recorded serial input, network packets, disk completions, and timer reads, so the guest does
exactly what it did when recorded, race for race. The console output is printed; at the end it
is compared with the recorded output (PREFIX.log).

With --gdb, QEMU waits for gdb on PORT before the first instruction:
    gdb build/kernel.elf -ex 'target remote :PORT'
"""

import argparse
import json
import os
import re
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


PASS_MARK = "[TEST] kernel: PASS"  # The last line of a passing boot: the replay stops after it


def clean(text: str) -> str:
    """Drop terminal escapes (CSI, OSC titles, charset selection) and carriage returns."""
    text = re.sub(r"\x1b\[[0-9;?]*[a-zA-Z]|\x1b\][^\x07]*\x07|\x1b[()][0-9A-Za-z]", "", text)
    return text.replace("\r", "")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("prefix", help="the recording, without extension (e.g. /tmp/rr/kernel-boot1)")
    ap.add_argument("--gdb", type=int, default=0, help="wait for gdb on this TCP port")
    ap.add_argument("--timeout", type=float, default=600.0, help="give up after this many seconds")
    ap.add_argument("--idle", type=float, default=30.0, help="stop after this many seconds without output")
    ap.add_argument("--quiet", action="store_true", help="print only the comparison")
    args = ap.parse_args()

    meta = json.load(open(args.prefix + ".json"))
    argv = list(meta["argv"])
    with tempfile.TemporaryDirectory(prefix="vos_replay_") as tmp:
        disk = os.path.join(tmp, "disk.img")
        shutil.copyfile(args.prefix + ".img", disk)
        out = []
        for a in argv:
            a = a.replace(meta["disk"], disk)
            a = a.replace("rr=record", "rr=replay")
            # Host ports and sockets of the recording may be taken now; the guest cannot tell
            a = re.sub(r"hostfwd=tcp:127\.0\.0\.1:\d+-", lambda m: f"hostfwd=tcp:127.0.0.1:{free_port()}-", a)
            a = re.sub(r"^unix:.*?qmp\.sock", f"unix:{tmp}/qmp.sock", a)
            a = re.sub(r"path=[^,]*\.wav", f"path={tmp}/out.wav", a)
            out.append(a)
        if args.gdb:
            out += ["-gdb", f"tcp::{args.gdb}", "-S"]
            print(f"replay: waiting for gdb on port {args.gdb}", file=sys.stderr)
        start = time.monotonic()
        proc = subprocess.Popen(out, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        output = b""
        last = time.monotonic()
        fd = proc.stdout.fileno()
        try:
            while time.monotonic() - start < args.timeout:
                ready, _, _ = select.select([fd], [], [], 0.2)
                if not ready:
                    # At the end of the log QEMU stops the guest; nothing more will come
                    if time.monotonic() - last > args.idle and not args.gdb:
                        break
                    continue
                chunk = os.read(fd, 65536)
                if not chunk:
                    break
                last = time.monotonic()
                output += chunk
                if not args.quiet:
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                # smoke.py stops a boot one line after the kernel's final report
                if b"\n" in output.partition(PASS_MARK.encode())[2]:
                    break
            else:
                print("\nreplay: timed out", file=sys.stderr)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        elapsed = time.monotonic() - start

    replayed = clean(output.decode("utf-8", "replace"))
    recorded = clean(open(args.prefix + ".log", errors="replace").read()) if os.path.exists(args.prefix + ".log") else ""
    with open(args.prefix + ".replay.log", "w") as f:
        f.write(replayed)
    # Compare the text, not the lines: how the bytes were split into reads and lines differs
    rec = re.sub(r"\s+", "", recorded)
    rep = re.sub(r"\s+", "", replayed)
    same = 0
    for a, b in zip(rec, rep):
        if a != b:
            break
        same += 1
    finished = PASS_MARK not in recorded or PASS_MARK in replayed
    print(f"\nreplay: {elapsed:.1f}s; {same} of {len(rec)} recorded characters match "
          f"({len(rep)} replayed)" + ("" if finished else f"; the replay did not reach {PASS_MARK!r}"),
          file=sys.stderr)
    if same < len(rec) and same < len(rep):
        print(f"replay: first difference at character {same}:\n  recorded: {rec[max(0, same - 40):same + 40]!r}"
              f"\n  replayed: {rep[max(0, same - 40):same + 40]!r}", file=sys.stderr)
        return 1
    return 0 if finished else 1


if __name__ == "__main__":
    sys.exit(main())
