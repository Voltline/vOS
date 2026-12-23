#!/usr/bin/env python3
"""Headless QEMU boot, L25, musl, and interactive shell smoke runner for vOS (RV64)."""

import os
import select
import subprocess
import sys
import time


SHELL_SCRIPT = (
    "uname\n"
    "ls /bin\n"
    "echo shell-ok > /tmp/sh_test.txt\n"
    "cat /tmp/sh_test.txt\n"
    "l25_hello\n"
    "exit\n"
)

REQUIRED_MARKERS = [
    "Welcome to vOS (RV64)!",
    "[INIT] PMM ready:",
    "[INIT] Sv39 VMM enabled:",
    "[TEST] mm: PASS",
    "[INIT] VFS ready",
    "[INIT] user init started (Phase 3 verification)",
    "[USER] pid=2 step=1",
    "[USER] pid=3 step=1",
    "[USER] pid=2 step=3",
    "[USER] pid=3 step=3",
    "[TEST] phase3: PASS",
    "[MUSL] hello from musl libc!",
    "[MUSL] uname: vOS 0.4.0 (riscv64)",
    "[TEST] musl: PASS",
    "[L25] hello from L25 on vOS RV64!",
    "[L25] vector len=4, vsum=100, sum(1..10)=55, float=3.14",
    "[TEST] l25: PASS",
    "=== vOS Interactive Shell (/bin/sh) ===",
    "vOS vos-rv64 0.4.0 riscv64",
    "l25_hello",
    "shell-ok",
    "[SH] bye",
    "[TEST] kernel: PASS",
]

FORBIDDEN_MARKERS = [
    "PANIC:",
    "FAIL",
]


def main() -> int:
    kernel_elf = sys.argv[1] if len(sys.argv) > 1 else "build/kernel.elf"
    cmd = [
        "qemu-system-riscv64",
        "-machine", "virt",
        "-bios", "default",
        "-nographic",
        "--no-reboot",
        "-kernel", kernel_elf,
    ]

    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )

    chunks = []
    sent_commands = False
    deadline = time.monotonic() + 8.0
    fd = proc.stdout.fileno()

    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([fd], [], [], 0.1)
            if ready:
                data = os.read(fd, 4096)
                if not data:
                    break
                chunks.append(data.decode("utf-8", errors="replace"))
                full = "".join(chunks)
                if not sent_commands and "vOS> " in full:
                    # Wait across multiple 10ms timer intervals while /bin/sh is idle
                    # at the prompt to guard against trap-return / interrupt regressions.
                    time.sleep(0.3)
                    proc.stdin.write(SHELL_SCRIPT.encode("utf-8"))
                    proc.stdin.flush()
                    sent_commands = True
                if "[TEST] kernel: PASS" in full:
                    break
    finally:
        proc.kill()
        proc.wait()

    output = "".join(chunks)

    for bad in FORBIDDEN_MARKERS:
        if bad in output:
            print(output)
            print(f"SMOKE TEST FAILED: found forbidden marker {bad!r}", file=sys.stderr)
            return 1

    missing = [m for m in REQUIRED_MARKERS if m not in output]
    if missing:
        print(output)
        print(f"SMOKE TEST FAILED: missing markers {missing}", file=sys.stderr)
        return 1

    for line in output.splitlines():
        if any(tag in line for tag in (
            "Welcome to vOS", "[INIT]", "[USER]", "[MUSL]", "[L25]",
            "[TEST]", "[SH]", "=== vOS", "vOS> ", "vOS vos-rv64", "shell-ok",
        )):
            print(line)
    print("SMOKE TEST PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
