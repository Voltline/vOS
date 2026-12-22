#!/usr/bin/env python3
"""Headless QEMU boot and kernel/userland self-test smoke runner for vOS (RV64)."""

import subprocess
import sys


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
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )

    try:
        output, _ = proc.communicate(timeout=4)
    except subprocess.TimeoutExpired:
        proc.kill()
        output, _ = proc.communicate()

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
        if any(tag in line for tag in ("Welcome to vOS", "[INIT]", "[USER]", "[MUSL]", "[TEST]", "[SYSCALL]")):
            print(line)
    print("SMOKE TEST PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
