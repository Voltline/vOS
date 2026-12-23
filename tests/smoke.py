#!/usr/bin/env python3
"""Headless QEMU boot, VirtIO-blk vFS persistence, L25, musl, and shell smoke runner."""

import os
import select
import shutil
import subprocess
import sys
import tempfile
import time


BOOT1_COMMANDS = (
    "uname\n"
    "export TEST_VAR=vos-env-ok\n"
    "env\n"
    "ls /bin | grep sh | wc\n"
    "musl_test alpha beta\n"
    "mkdir /home/sub\n"
    "cd /home/sub\n"
    "pwd\n"
    "echo persist-vFS-2026 > note.txt\n"
    "mv note.txt ../renamed.txt\n"
    "echo temp-del > trash.txt\n"
    "rm trash.txt\n"
    "cd ..\n"
    "pwd\n"
    "stat renamed.txt\n"
    "wc < renamed.txt > /tmp/wc.out\n"
    "cat /tmp/wc.out\n"
    "cat renamed.txt\n"
    "rmdir sub\n"
    "mkdir /home/keep\n"
    "echo kept-in-dir > /home/keep/info.txt\n"
    "echo line-two >> /home/keep/info.txt\n"
    "cat < /home/keep/info.txt | grep line-two | wc\n"
    "touch /home/keep/empty.txt\n"
    "cp /home/keep/info.txt /tmp/info_copy.txt\n"
    "head -n 1 /tmp/info_copy.txt\n"
    "tail -n 1 /tmp/info_copy.txt\n"
    "cat /tmp/info_copy.txt | nl\n"
    "tree /home\n"
    "echo beta > /tmp/items.txt\n"
    "echo alpha >> /tmp/items.txt\n"
    "echo beta >> /tmp/items.txt\n"
    "sort /tmp/items.txt | uniq -c\n"
    "find /home -name empty\n"
    "hexdump /home/renamed.txt\n"
    "calc 6 x 7\n"
    "cpp_test\n"
    "smp_test\n"
    "net_test\n"
    "posix_test\n"
    "bash --version | head -n 1\n"
    "bash\n"
    "arr=(10 20 30); sum=0; for x in \"${arr[@]}\"; do sum=$((sum + x)); done\n"
    "add_calc() { calc \"$1\" + \"$2\"; }\n"
    "res=$(add_calc 100 23)\n"
    "echo \"BASH_OK:$sum:$res\"\n"
    "if (echo vos-bash | grep bash | wc | grep 1 > /dev/null); then echo SUBSHELL_PIPE_OK; fi\n"
    "printf '#!/bin/bash\\necho SHEBANG_OK:%s\\n' '$1' > /tmp/hi.sh\n"
    "/tmp/hi.sh vOS52\n"
    "exit\n"
    "vlangc /home/calc.vl -emit-ir -o /tmp/calc.ll\n"
    "grep target /tmp/calc.ll\n"
    "grep __vlang_user_main /tmp/calc.ll | head -n 1\n"
    "llc -mtriple=riscv64-unknown-linux-musl -march=riscv64 -mattr=+m,+a,+f,+d,+c -filetype=obj /tmp/calc.ll -o /tmp/calc.o\n"
    "ld.lld -static --gc-sections /usr/lib/crt1.o /usr/lib/crti.o /tmp/calc.o /usr/lib/libl25rt.a /usr/lib/libc.a /usr/lib/libclang_rt.builtins.a /usr/lib/crtn.o -o /tmp/my_calc\n"
    "/tmp/my_calc 100 + 234\n"
    "vlangc /home/calc.vl -o /tmp/my_calc_1cmd\n"
    "/tmp/my_calc_1cmd 500 + 277\n"
    "vlang_tool hello-vlang\n"
    "l25_hello\n"
    "exit\n"
)

BOOT2_COMMANDS = (
    "cat /home/renamed.txt\n"
    "cat /home/keep/info.txt\n"
    "stat /home/sub\n"
    "cd /home/keep\n"
    "cat ../renamed.txt\n"
    "exit\n"
)

BOOT1_REQUIRED = [
    "Welcome to vOS (RV64)!",
    "[INIT] PMM ready:",
    "[INIT] Sv39 VMM enabled:",
    "[TEST] mm: PASS",
    "[INIT] VirtIO-blk ready:",
    "[INIT] VFS ready (/dev, /tmp, /disk, /bin, /home mounted on vFS v2)",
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
    'target triple = "riscv64-unknown-linux-musl"',
    "define i32 @__vlang_user_main()",
    "334",
    "777",
    "[VLANG] hello from vLang (.vl) on vOS RV64!",
    "env=vos-env-ok even_sum=30 cls=pos",
    "[VLANG] arg1=hello-vlang",
    "[VLANG] file='vLang-on-vOS!' size=13",
    "[TEST] vlang: PASS",
    "[SH] bye",
    "[TEST] kernel: PASS",
]

BOOT2_REQUIRED = [
    "=== vOS Interactive Shell (/bin/sh) ===",
    "persist-vFS-2026",
    "kept-in-dir",
    "line-two",
    "stat: cannot stat '/home/sub'",
    "[SH] bye",
    "[TEST] kernel: PASS",
]

FORBIDDEN_MARKERS = [
    "PANIC:",
    "FAIL",
]


def run_boot(kernel_elf: str, disk_img: str, commands: str, wait_idle: float) -> str:
    cmd = [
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
    ]

    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )

    chunks = []
    sent = False
    deadline = time.monotonic() + 60.0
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
                if not sent and "vOS> " in full:
                    if wait_idle > 0:
                        time.sleep(wait_idle)
                    proc.stdin.write(commands.encode("utf-8"))
                    proc.stdin.flush()
                    sent = True
                if "[TEST] kernel: PASS" in full:
                    break
    finally:
        proc.kill()
        proc.wait()

    return "".join(chunks)


def check_output(label: str, output: str, required: list[str]) -> bool:
    for bad in FORBIDDEN_MARKERS:
        if bad in output:
            print(output)
            print(f"{label} FAILED: found forbidden marker {bad!r}", file=sys.stderr)
            return False
    missing = [m for m in required if m not in output]
    if missing:
        print(output)
        print(f"{label} FAILED: missing markers {missing}", file=sys.stderr)
        return False
    return True


def main() -> int:
    kernel_elf = sys.argv[1] if len(sys.argv) > 1 else "build/kernel.elf"
    disk_img = sys.argv[2] if len(sys.argv) > 2 else "build/disk.img"

    with tempfile.NamedTemporaryFile(prefix="vos_disk_", suffix=".img", delete=False) as tf:
        tmp_disk = tf.name
    shutil.copyfile(disk_img, tmp_disk)

    try:
        out1 = run_boot(kernel_elf, tmp_disk, BOOT1_COMMANDS, wait_idle=0.25)
        if not check_output("BOOT 1", out1, BOOT1_REQUIRED):
            return 1

        out2 = run_boot(kernel_elf, tmp_disk, BOOT2_COMMANDS, wait_idle=0.05)
        if not check_output("BOOT 2 (PERSISTENCE)", out2, BOOT2_REQUIRED):
            return 1

        print("--- Boot 1 Summary ---")
        for line in out1.splitlines():
            if any(tag in line for tag in (
                "Welcome to vOS", "[INIT]", "[MUSL]", "[L25]", "[TEST]",
                "[SH]", "vOS> ", "vOS vos-rv64", "persist-vFS-2026",
            )):
                print(line)
        print("--- Boot 2 Persistence Check ---")
        for line in out2.splitlines():
            if any(tag in line for tag in ("vOS> ", "persist-vFS-2026", "[SH]", "[TEST] kernel:")):
                print(line)
        print("SMOKE TEST PASSED (INCLUDING REBOOT PERSISTENCE)")
        return 0
    finally:
        if os.path.exists(tmp_disk):
            os.remove(tmp_disk)


if __name__ == "__main__":
    raise SystemExit(main())
