#!/usr/bin/env python3
"""Headless QEMU smoke runner.

Each group boots its own QEMU on a private copy of the disk image, so groups are
independent and run in parallel. Usage: smoke.py [kernel.elf] [disk.img] [group...]
"""

import os
import select
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "toolchain"))
import fsckvfs  # noqa: E402

# Markers every boot must print.
BOOT_REQUIRED = [
    "Welcome to vOS (RV64)!",
    "[INIT] PMM ready:",
    "[INIT] Sv39 VMM enabled:",
    "[TEST] mm: PASS",
    "[INIT] VirtIO-blk ready:",
    "[INIT] VFS ready (vFS v3 root, tmpfs on /tmp, devfs on /dev)",
    "[INIT] SMP ready: 2 hart(s) online",
    "[INIT] VirtIO-net ready:",
    "[TEST] net-icmp: PASS (ping 10.0.2.2 reply ok)",
    "[INIT] user init started (Phase 3 verification)",
    "[TEST] phase3: PASS",
    "[MUSL] hello from musl libc!",
    "[TEST] musl: PASS",
    "[L25] hello from L25 on vOS RV64!",
    "[TEST] l25: PASS",
    "=== vOS Interactive Shell (/bin/sh) ===",
    "[SH] bye",
    "[TEST] kernel: PASS",
]

CORE_COMMANDS = [
    "uname",
    "export TEST_VAR=vos-env-ok",
    "env",
    "ls /bin | grep sh | wc",
    "musl_test alpha beta",
    "mkdir /home/sub",
    "cd /home/sub",
    "pwd",
    "echo persist-vFS-2026 > note.txt",
    "mv note.txt ../renamed.txt",
    "echo temp-del > trash.txt",
    "rm trash.txt",
    "cd ..",
    "pwd",
    "stat renamed.txt",
    "wc < renamed.txt > /tmp/wc.out",
    "cat /tmp/wc.out",
    "cat renamed.txt",
    "rmdir sub",
    "mkdir /home/keep",
    "echo kept-in-dir > /home/keep/info.txt",
    "echo line-two >> /home/keep/info.txt",
    "cat < /home/keep/info.txt | grep line-two | wc",
    "touch /home/keep/empty.txt",
    "cp /home/keep/info.txt /tmp/info_copy.txt",
    "head -n 1 /tmp/info_copy.txt",
    "tail -n 1 /tmp/info_copy.txt",
    "cat /tmp/info_copy.txt | nl",
    "tree /home",
    "echo beta > /tmp/items.txt",
    "echo alpha >> /tmp/items.txt",
    "echo beta >> /tmp/items.txt",
    "sort /tmp/items.txt | uniq -c",
    "find /home -name empty",
    "hexdump /home/renamed.txt",
    "calc 6 x 7",
    "vlang_tool hello-vlang",
    "l25_hello",
    "exit",
]

CORE_REQUIRED = [
    "vOS vos-rv64 0.4.0 riscv64",
    "PATH=/bin",
    "TEST_VAR=vos-env-ok",
    "2 2 8",
    "argv1=alpha argv2=beta env:TEST_VAR=vos-env-ok",
    "/home/sub",
    "renamed.txt: type=file",
    "size=17",
    "1 1 17",
    "persist-vFS-2026",
    "1 1 9",
    "   1  kept-in-dir",
    "   2  line-two",
    "|- keep/",
    "  |- empty.txt",
    "   1 alpha",
    "   2 beta",
    "/home/keep/empty.txt",
    "70 65 72 73 69 73 74 2d",
    "42",
    "[VLANG] hello from vLang (.vl) on vOS RV64!",
    "env=vos-env-ok even_sum=30 cls=pos",
    "[VLANG] arg1=hello-vlang",
    "[VLANG] file='vLang-on-vOS!' size=13",
    "[TEST] vlang: PASS",
]

POSIX_COMMANDS = [
    "cpp_test",
    "smp_test",
    "net_test",
    "posix_test",
    "bash --version | head -n 1",
    "bash",
    'arr=(10 20 30); sum=0; for x in "${arr[@]}"; do sum=$((sum + x)); done',
    'add_calc() { calc "$1" + "$2"; }',
    "res=$(add_calc 100 23)",
    'echo "BASH_OK:$sum:$res"',
    "if (echo vos-bash | grep bash | wc | grep 1 > /dev/null); then echo SUBSHELL_PIPE_OK; fi",
    "printf '#!/bin/bash\\necho SHEBANG_OK:%s\\n' '$1' > /tmp/hi.sh",
    "bash /tmp/hi.sh vOS52",
    "exit",
    "exit",
]

POSIX_REQUIRED = [
    "[CPP] hello from C++20 libc++ on vOS RV64!",
    "[TEST] cpp: PASS",
    "[SMP] pthreads=4 counter=10000 signals=2",
    "[TEST] smp: PASS",
    "[NET] udp='hello-udp-vOS' tcp='echo:vLang-TCP'",
    "[TEST] net: PASS",
    "[POSIX] tty=80x24 fork+execve+pipe+poll=42",
    "[TEST] posix: PASS",
    "GNU bash, version 5.2.37",
    "BASH_OK:60:123",
    "SUBSHELL_PIPE_OK",
    "SHEBANG_OK:vOS52",
]

TOOLCHAIN_COMMANDS = [
    "vlangc /home/calc.vl -emit-ir -o /tmp/calc.ll",
    "grep target /tmp/calc.ll",
    "grep __vlang_user_main /tmp/calc.ll | head -n 1",
    "llc -mtriple=riscv64-unknown-linux-musl -march=riscv64 -mattr=+m,+a,+f,+d,+c -filetype=obj /tmp/calc.ll -o /tmp/calc.o",
    "ld.lld -static --gc-sections /usr/lib/crt1.o /usr/lib/crti.o /tmp/calc.o /usr/lib/libl25rt.a /usr/lib/libc.a /usr/lib/libclang_rt.builtins.a /usr/lib/crtn.o -o /tmp/my_calc",
    "/tmp/my_calc 100 + 234",
    "vlangc /home/calc.vl -o /tmp/my_calc_1cmd",
    "/tmp/my_calc_1cmd 500 + 277",
    "exit",
]

TOOLCHAIN_REQUIRED = [
    'target triple = "riscv64-unknown-linux-musl"',
    "define i32 @__vlang_user_main()",
    "334",
    "777",
]

# Second boot of the core group's disk: verifies persistence across reboots.
PERSIST_COMMANDS = [
    "cat /home/renamed.txt",
    "cat /home/keep/info.txt",
    "stat /home/sub",
    "cd /home/keep",
    "cat ../renamed.txt",
    "exit",
]

PERSIST_REQUIRED = [
    "=== vOS Interactive Shell (/bin/sh) ===",
    "persist-vFS-2026",
    "kept-in-dir",
    "line-two",
    "stat: cannot stat '/home/sub'",
    "[SH] bye",
    "[TEST] kernel: PASS",
]

KERNEL_COMMANDS = ["kernel_test", "exit"]
KERNEL_REQUIRED = ["[TEST] kernel_test: PASS"]

# Real terminal job control. A (marker, text) step waits for new output containing the marker
# before typing the text verbatim.
JOBS_COMMANDS = [
    "bash --norc",
    ("bash-5.2#", "kernel_test spin\n"),
    ("spinning", "\x03"),
    ("bash-5.2#", "echo int=$?\n"),
    ("int=130", "kernel_test hold\n"),
    ("holding", "\x1a"),
    ("Stopped", "jobs; echo tstp=$?\n"),
    ("tstp=0", "bg %1\n"),
    ("bash-5.2#", "fg %1\n"),
    ("kernel_test hold", "\x03"),
    ("bash-5.2#", "echo fg=$?\n"),
    ("fg=130", "kernel_test hold & sleep_pid=$!\n"),
    ("holding", "kill $sleep_pid; wait $sleep_pid; echo kill=$?\n"),
    ("kill=143", "exit\n"),
    ("vOS> ", "exit\n"),
]
JOBS_REQUIRED = []

FS_COMMANDS = [
    "fs_test",
    "fs_test persist-write",
    "bash --norc",
    "read x < <(echo procsub); echo \"PS=$x\"",
    "cat_fd() { while read -r l; do echo \"$1$l\"; done; }; cat_fd CF: < <(echo a; echo b)",
    "exit",
    "exit",
]
FS_REQUIRED = ["[TEST] fs_test: PASS", "[TEST] fs persist-write: PASS", "PS=procsub", "CF:b"]
FS_REBOOT = (["fs_test persist-check", "exit"], ["[TEST] fs persist-check: PASS"])

GROUPS = {
    "core": [(CORE_COMMANDS, CORE_REQUIRED), (PERSIST_COMMANDS, PERSIST_REQUIRED)],
    "posix": [(POSIX_COMMANDS, POSIX_REQUIRED)],
    "fs": [(FS_COMMANDS, FS_REQUIRED), FS_REBOOT],
    "kernel": [(KERNEL_COMMANDS, KERNEL_REQUIRED)],
    "jobs": [(JOBS_COMMANDS, JOBS_REQUIRED)],
    "toolchain": [(TOOLCHAIN_COMMANDS, TOOLCHAIN_REQUIRED)],
}

FORBIDDEN_MARKERS = ["PANIC:", "FAIL"]
BOOT_TIMEOUT = 60.0
IDLE_TIMEOUT = 20.0  # Longest silent stretch in a healthy run is a few seconds


def run_boot(kernel_elf: str, disk_img: str, commands: list) -> str:
    proc = subprocess.Popen(
        [
            "qemu-system-riscv64",
            "-machine", "virt",
            "-smp", "2",
            "-m", "512M",
            "-bios", "default",
            "-nographic",
            "--no-reboot",
            "-drive", f"file={disk_img},format=raw,if=none,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-netdev", "user,id=net0",
            "-device", "virtio-net-device,netdev=net0",
            "-kernel", kernel_elf,
        ],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    output = ""
    steps = [c if isinstance(c, tuple) else ("", c + "\n") for c in commands]
    steps[0] = ("vOS> ", steps[0][1])
    seen = 0  # Output before this offset has been matched already
    deadline = time.monotonic() + BOOT_TIMEOUT
    last_output = time.monotonic()
    fd = proc.stdout.fileno()
    try:
        while time.monotonic() < min(deadline, last_output + IDLE_TIMEOUT):
            ready, _, _ = select.select([fd], [], [], 0.1)
            if not ready:
                continue
            data = os.read(fd, 65536)
            if not data:
                break
            last_output = time.monotonic()
            output += data.decode("utf-8", errors="replace")
            while steps and (at := output.find(steps[0][0], seen)) >= 0:
                marker, text = steps.pop(0)
                seen = at + len(marker)
                proc.stdin.write(text.encode())
                proc.stdin.flush()
            if "\n" in output.partition("[TEST] kernel: PASS")[2] or "\n" in output.partition("PANIC:")[2]:
                break
        else:
            output += f"\n<waiting for {steps[0][0]!r}>" if steps else ""
            output += "\n<timed out>\n"
    finally:
        proc.kill()
        proc.wait()
    return output


def copy_image(src: str, dst: str) -> None:
    # Clone on APFS, which is instant and uses no space until the guest writes.
    if sys.platform != "darwin" or subprocess.run(["cp", "-c", src, dst], stderr=subprocess.DEVNULL).returncode:
        shutil.copyfile(src, dst)


def run_group(name: str, kernel_elf: str, disk_img: str) -> tuple[bool, str]:
    start = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="vos_smoke_") as tmp:
        disk = os.path.join(tmp, "disk.img")
        copy_image(disk_img, disk)
        for boot, (commands, required) in enumerate(GROUPS[name], 1):
            output = run_boot(kernel_elf, disk, commands)
            bad = [m for m in FORBIDDEN_MARKERS if m in output]
            missing = [m for m in BOOT_REQUIRED + required if m not in output]
            if bad or missing:
                return False, (f"{output}\n{name} (boot {boot}) FAILED: "
                               f"forbidden={bad} missing={missing}")
        problems = fsckvfs.check(disk)
        if problems:
            return False, f"{name} FAILED: the disk image is inconsistent\n" + "\n".join(problems[:20])
    return True, f"{name}: PASS ({time.monotonic() - start:.1f}s)"


def main() -> int:
    kernel_elf = sys.argv[1] if len(sys.argv) > 1 else "build/kernel.elf"
    disk_img = sys.argv[2] if len(sys.argv) > 2 else "build/disk.img"
    names = sys.argv[3:] or list(GROUPS)
    # Each guest has two harts, so cap concurrency at half of the host CPUs.
    workers = max(1, min(len(names), (os.cpu_count() or 2) // 2))
    ok = True
    with ThreadPoolExecutor(workers) as pool:
        for passed, report in pool.map(lambda n: run_group(n, kernel_elf, disk_img), names):
            print(report)
            ok = ok and passed
    print("SMOKE TEST PASSED (INCLUDING REBOOT PERSISTENCE)" if ok else "SMOKE TEST FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
