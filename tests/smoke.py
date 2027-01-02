#!/usr/bin/env python3
"""Headless QEMU smoke runner.

Each group boots its own QEMU on a private copy of the disk image, so groups are
independent and run in parallel. Usage: smoke.py [kernel] [disk.img] [group...]
VOS_ARCH=aarch64 selects AArch64, whose kernel is the Image (build/aarch64/kernel.img).
"""

import codecs
import hashlib
import json
import http.server
import threading
import os
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "toolchain"))
import fsckvfs  # noqa: E402

ARCH = os.environ.get("VOS_ARCH", "riscv64")  # The Makefile passes ARCH as VOS_ARCH
# QEMU's record/replay (VOS_RECORD=DIR) supports one CPU only: record single-hart runs
if os.environ.get("VOS_RECORD"):
    os.environ.setdefault("VOS_SMP", "1")
TRIPLE = f"{ARCH}-unknown-linux-musl"
LLC_ARCH_FLAGS = {
    "riscv64": "-march=riscv64 -mattr=+m,+a,+f,+d,+c",
    "aarch64": "-march=aarch64",
}[ARCH]

# Markers every boot must print.
BOOT_REQUIRED = [
    f"Welcome to vOS ({ARCH})!",
    "[INIT] PMM ready:",
    "[INIT] VMM enabled:",
    "[TEST] mm: PASS",
    "[INIT] VirtIO-blk ready:",
    "[INIT] VFS ready (vFS v5 root, tmpfs on /tmp, devfs on /dev, procfs on /proc)",
    f"[INIT] SMP ready: {os.environ.get('VOS_SMP', '2')} hart(s) online",
    "[INIT] VirtIO-net ready:",
    "[TEST] net-icmp: PASS (ping 10.0.2.2 reply ok)",
    "[TEST] kernel: PASS",
]

# Login shell prompt (the end of PS1 in /etc/bash.bashrc). Bash also redraws it after input, so
# steps should wait for command output where possible.
PROMPT = "\x1b[0m# "
# fish is the login shell (root@vos ~# ); every boot replaces it with bash, which the steps are written for.
FISH_LOGIN_PROMPT = "\x1b[m# \x1b]133;B\x1b\\"
USER_PROMPT = "\x1b[m> \x1b]133;B\x1b\\"  # fish for a user other than root
# Every boot logs in as root; when the steps end the session, init starts login again, and the
# boot logs in once more to power off. Those last steps are skipped if the steps power off themselves.
LOGIN_STEPS = [("login: ", "root\n"), ("Password: ", "vos\n")]
BOOT_PREFIX = LOGIN_STEPS + [(FISH_LOGIN_PROMPT, "exec bash -l\n")]
BOOT_SUFFIX = LOGIN_STEPS + [(FISH_LOGIN_PROMPT, "poweroff\n")]


def in_vsh(commands: list) -> list:
    """Run commands in vsh, which puts the first-party tools before BusyBox in PATH."""
    first, *rest = commands
    return [(PROMPT, "exec vsh\n"), ("vOS> ", first + "\n"), *rest]


CORE_COMMANDS = [
    "boot_test",
    "/usr/vos/bin/visor_test",
    "/usr/vos/bin/kit_test",
    "/usr/vos/bin/ui_test",
    "/usr/vos/bin/scene_test",
    "uname",
    "export TEST_VAR=vos-env-ok",
    "env",
    "ls /bin | grep vsh | wc",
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
    "find /home -name 'empty*'",
    "hexdump /home/renamed.txt",
    "calc 6 x 7",
    "/usr/vos/bin/anim_test",
    "/usr/vos/bin/text_test",
    "/usr/vos/bin/i18n_test",
    "/usr/vos/bin/vector_test",
    "/usr/vos/bin/sysctl_test",
    "/usr/vos/bin/settings_test",
    "/usr/vos/bin/keymap_test",
    "/usr/vos/bin/prefs_backend_test",
    "vlang_tool hello-vlang",
    "vlang_hello",
    "exit",
]

CORE_REQUIRED = [
    "[INIT] raw syscall test started",
    "[TEST] phase3: PASS",
    "[TEST] musl: PASS",
    "[TEST] vlang_hello: PASS",
    "[TEST] anim_test: PASS",
    "[TEST] text_test: PASS",
    "[TEST] i18n_test: PASS",
    "[TEST] vector_test: PASS",
    "[TEST] sysctl_test: PASS",
    "[TEST] settings_test: PASS",
    "[TEST] keymap_test: PASS",
    "[TEST] prefs_backend_test: PASS",
    "[TEST] visor_test: PASS",
    "[TEST] kit_test: PASS",
    "[TEST] ui_test: PASS",
    "[TEST] scene_test: PASS",
    "[SH] bye",
    f"vOS vos 0.4.0 {ARCH}",
    "PATH=/usr/vos/bin:/bin",
    "TEST_VAR=vos-env-ok",
    "        1         1         4",
    "argv1=alpha argv2=beta env:TEST_VAR=vos-env-ok",
    "/home/sub",
    "renamed.txt: type=file",
    "size=17",
    "        1         1        17",
    "persist-vFS-2026",
    "        1         1         9",
    "   1  kept-in-dir",
    "   2  line-two",
    "|-- keep",
    "|   |-- empty.txt",
    "      1 alpha",
    "      2 beta",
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
    "os_test",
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
    "files nil",
    "0 7 137",
    "A PIPE 0 0 0",
    "processes nil",
    "signals nil",
    "before after",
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
    f"llc -mtriple={TRIPLE} {LLC_ARCH_FLAGS} -filetype=obj /tmp/calc.ll -o /tmp/calc.o",
    "ld.lld -static --gc-sections /usr/lib/crt1.o /usr/lib/crti.o /tmp/calc.o /usr/lib/libvlangrt.a /usr/lib/libc.a /usr/lib/libclang_rt.builtins.a /usr/lib/crtn.o -o /tmp/my_calc",
    "/tmp/my_calc 100 + 234",
    "vlangc /home/calc.vl -o /tmp/my_calc_1cmd",
    "/tmp/my_calc_1cmd 500 + 277",
    # async functions are coroutines, which the native vlangc lowers with clang instead of llc
    "vlangc /home/async_basic.vl -o /tmp/async_basic",
    "/tmp/async_basic",
    "exit",
]

TOOLCHAIN_REQUIRED = [
    f'target triple = "{TRIPLE}"',
    "define i32 @__vlang_user_main()",
    "334",
    "777",
    "42 43 3 w2",
    "3 true",
    "1275",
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
    "=== vOS Interactive Shell (vsh) ===",
    "persist-vFS-2026",
    "kept-in-dir",
    "line-two",
    "stat: cannot stat '/home/sub'",
    "[SH] bye",
    "[TEST] kernel: PASS",
]

KERNEL_COMMANDS = ["kernel_test", "simd_test", "vlang_simd_test", "cap_test", "port_test", "drv_test service", "drv_test device", "launchd_test", "wq_test", "pool_test", "uring_test", "regress_test", "exit"]
KERNEL_REQUIRED = ["[TEST] kernel_test: PASS", "[TEST] simd_test: PASS", "[TEST] vlang_simd_test: PASS", "[TEST] cap_test: PASS",
                   "[TEST] port_test: PASS", "[TEST] drv_test service: PASS", "[TEST] drv_test device: PASS", "[TEST] launchd_test: PASS", "[TEST] wq_test: PASS", "[TEST] pool_test: PASS",
                   "[TEST] uring_test: PASS", "io_uring:", "[TEST] regress_test: PASS"]

# Vitra, the software 3D renderer (docs/vitra-plan.md): its unit tests with the default worker
# count and with one worker, whose results must match
VITRA_COMMANDS = ["busybox env VITRA_VALIDATE=1 vitra_test",
                  "busybox env VITRA_WORKERS=1 vitra_test workers_same",
                  "busybox env VITRA_VALIDATE=1 /usr/vos/bin/vitra_vsl_test",
                  "ls /usr/share/vim/vim91/syntax/vsl.vim",
                  "exit"]
VITRA_REQUIRED = ["[TEST] vitra_test: PASS",
                  "[TEST] vitra workers_same: PASS",
                  "[TEST] vitra_vsl_runtime: PASS",
                  "vsl.vim"]

# Real terminal job control. A (marker, text) step waits for new output containing the marker
# before typing the text verbatim.
JOBS_COMMANDS = [
    (PROMPT, "bash --norc\n"),
    ("bash-5.2#", "kernel_test spin\n"),
    ("spinning", "\x03"),
    ("bash-5.2#", "echo int=$?\n"),
    ("int=130", "kernel_test hold\n"),
    ("holding", "\x1a"),
    ("Stopped", "jobs; echo tstp=$?\n"),
    ("tstp=0", "bg %1\n"),
    # Wait for bg's report: a prompt seen earlier would send fg before bash read "bg %1", and
    # the ^C below flushes input that bash has not read yet
    ("kernel_test hold &", "fg %1\n"),
    # bash names the job before it hands the terminal over: a ^C sent then would reach bash,
    # so wait for the job to see that it has it
    ("foreground", "\x03"),
    ("bash-5.2#", "echo fg=$?\n"),
    ("fg=130", "kernel_test hold & sleep_pid=$!\n"),
    ("holding", "kill $sleep_pid; wait $sleep_pid; echo kill=$?\n"),
    ("kill=143", "exit\n"),
    # Full-screen programs and an unprivileged login
    (PROMPT, "seq 100 > /tmp/n; vi /tmp/n\n"),
    ('"/tmp/n" 100L', "ddihello "),  # vi is Vim
    ("hello", "\x0f:wq\n"),  # Ctrl-O runs :wq from insert mode, without Escape's timeout
    (PROMPT, "head -1 /tmp/n; echo lines=$(wc -l < /tmp/n)\n"),
    ("lines=99", "less /tmp/n\n"),
    ("hello 2", "G"),
    ("100", "q"),
    (PROMPT, "echo ready; cat\n"),
    ("\rready", "echoed\n"),
    ("echoed\r\nechoed", "\x03"),
    (PROMPT, "echo cat=$?; su - vos\n"),
    ("cat=130", ""),
    (USER_PROMPT, "echo me=(id -un):$PWD; echo x > /etc/passwd; echo denied=$status\n"),  # vos logs in to fish
    ("me=vos:/home/vos", ""),
    ("denied=1", "exit\n"),
    (PROMPT, "poweroff\n"),
]
JOBS_REQUIRED = []

FS_COMMANDS = [
    "fs_test",
    "clone_test",
    "blk_test",
    "journal_test check",
    "journal_test conc",
    "fs_test persist-write",
    "bash --norc",
    "read x < <(echo procsub); echo \"PS=$x\"",
    "cat_fd() { while read -r l; do echo \"$1$l\"; done; }; cat_fd CF: < <(echo a; echo b)",
    "exit",
    "exit",
]
FS_REQUIRED = ["[TEST] fs_test: PASS", "[TEST] clone_test: PASS", "[TEST] blk_test: PASS", "[TEST] journal_test: PASS", "[TEST] vfs_conc: PASS", "[TEST] fs persist-write: PASS", "PS=procsub", "CF:b"]
FS_REBOOT = (in_vsh(["fs_test persist-check", "exit"]), ["[TEST] fs persist-check: PASS"])

# The login environment: Bash with BusyBox tools. Each line prints a tag that must match.
BASH_CHECKS = [
    ("echo $0 $SHELL $HOME $TERM $LANG", "bash /bin/fish /root xterm C.UTF-8"),  # bash runs under the fish login
    ("sh -c 'echo $0; readlink /bin/sh'| tr '\\n' ' '", "sh bash "),
    ("cat /etc/hostname; hostname; uname -sm", f"vos vos vOS {ARCH}"),
    ("id; su vos -c id", "uid=0(root) gid=0(root) groups=0(root) uid=1000(vos) gid=1000(vos) groups=1000(vos),44(video),105(input),100(users)"),
    ("cd /tmp; mkdir -p a/b/c; touch a/b/c/f; ln -s b a/l; ls -F a; rm -r a; ls -d a 2>&1", "b/ l@ ls: a: No such file or directory"),
    ("umask 022; echo hi >x; chmod 640 x; chown vos:users x; ls -l x | awk '{print $1, $3, $4}'", "-rw-r----- vos users"),
    ("printf '#!/bin/sh\\necho ran $1\\n' >s; chmod +x s; ./s ok", "ran ok"),
    ("seq 10 | sed -n '3,5p' | awk '{s+=$1} END {print s, NR}'", "12 3"),
    ("printf 'b 2\\na 1\\n' | sort | tr a-z A-Z | paste -s -d, -", "A 1,B 2"),
    ("seq 5 | head -2 | wc -l; seq 5 | tail -1", "2 5"),
    ("find /etc -name 'pass*' -type f -exec basename {} \\;", "passwd"),
    ("echo one two | xargs -n1 echo -", "- one - two"),
    ("mkdir d; echo data >d/f; tar czf t.tgz d; rm -r d; tar xzf t.tgz; cat d/f; tar tzf t.tgz", "data d/ d/f"),
    ("echo hello | gzip | gunzip; echo hello | bzip2 | bunzip2", "hello hello"),
    ("echo vOS | sha256sum | cut -c1-16", "3195de9e91551da5"),
    ("diff <(seq 3) <(seq 4) | grep '^+[^+]'", "+4"),
    ("echo '2^64' | bc; echo $((6*7)); expr 6 '*' 7", "18446744073709551616 42 42"),
    ("date -d @0 -u +%F; touch -d '2020-01-02 03:04' y; stat -c %y y | cut -c1-16", "1970-01-01 2020-01-02 03:04"),
    ("sleep 30 & until pgrep -x sleep >/dev/null; do :; done; ps -o comm,args | grep '[s]leep 30'; kill $!; wait $!; echo $?; pgrep sleep | wc -l", "sleep sleep 30 143 0"),
    ("cat /proc/self/comm; readlink /proc/self/exe; readlink /proc/self/cwd", "cat /bin/busybox /root"),
    ("free | awk 'NR==2 {print ($2 > 200000 && $4 > 0)}'; df / | awk 'NR==2 {print $1, $6}'", "1 /dev/vda /"),
    ("timeout 1 sleep 5; echo $?; nproc; test -e /proc/loadavg && uptime | grep -c load", f"143 {os.environ.get('VOS_SMP', '2')} 1"),
    ("for i in {1..3}; do echo $i; done | tee t | tac; wc -c <t", "3 2 1 6"),
    ("shopt -s globstar; cd /etc; echo **/pass*; cd - >/dev/null; pwd", "passwd /root"),
    ("stty size; stty -a | grep -c icanon", "24 80 1"),
    ("tty; tty </dev/tty; readlink /proc/self/fd/2; ls /proc/self/fd | head -3 | tr -d '\\n'", "/dev/console /dev/console /dev/console 012"),
    ("dd if=/dev/zero of=z bs=1k count=100 2>/dev/null; du -k z | cut -f1; stat -c %s z; rm z", "100 102400"),
    ("printf 'x\\ny\\n' >p; printf 'x\\nz\\n' >q; diff -u p q >pq; patch p pq >/dev/null; cat p", "x z"),
    ("command time -f %e sleep 0.2 2>&1 | awk '{print ($1 >= 0.2 && $1 < 1)}'", "1"),
    ("od -An -tx1 /bin/busybox | head -1 | cut -c1-12", " 7f 45 4c 46"),
    ("vopen -l | grep -c 'Glass Lens.org.vos.lens./Applications/Lens.app'; vopen /tmp 2>/dev/null; echo $?", "1 1"),
    ("mkdir now; echo $(($(date +%s) - $(stat -c %Y now) < 60)); rmdir now", "1"),
    # Commands written in vLang
    ("mkdir o; touch o/b o/a o/B; ls -r o; ls --color=always -d o | od -An -c | tr -d ' '; rm -r o", "b a B 033[1;34mo033[0m\\n"),
    ("printf 'b\\na\\nab\\nB\\n' | /usr/vos/bin/sort -r", "b ab a B"),
    # vLang cp, sort and find are /bin's (Phase 28 R4)
    ("cd /tmp; mkdir -p cs/d; echo x >cs/d/f; chmod 750 cs/d/f; ln -s f cs/d/l; cp -a cs/d cs/e; ls -l cs/e/f | cut -c1-10; "
     "test -L cs/e/l && echo LINK; cp -r cs/d cs/e; ls cs/e | tr '\\n' ' '; cp cs/d/f cs/d/f 2>&1; rm -r cs", "-rwxr-x--- LINK d f l cp: 'cs/d/f' and the source are the same file"),
    ("printf 'a:10\\nb:9\\nc:100\\n' | sort -t: -k2n | paste -s -d, -; printf 'x\\nx\\ny\\n' | sort -u -r | paste -s -d, -", "b:9,a:10,c:100 y,x"),
    ("cd /tmp; mkdir -p fd/a/b; touch fd/a/x.c fd/a/b/y.c fd/z.h; find fd -name a -prune -o -type f -print; "
     "find fd -name '*.c' -exec echo C {} +; find fd -name '*.c' -delete; find fd -type d -empty -delete; find fd | sort | paste -s -d, -; rm -r fd",
     "fd/z.h C fd/a/b/y.c fd/a/x.c fd,fd/z.h"),
    ("for c in cat cp df du find grep head ls ln mkdir mv rm sort tail tee tree uniq wc; do readlink /bin/$c; done; type -P ls; readlink /bin/cut", "/bin/ls busybox"),
    ("cd /tmp; echo one >mf1; echo two >mf2; mv -n mf1 mf2; cat mf2; mv mf1 /home/mf1; cat /home/mf1; mv /home/mf1 mf3; ln mf3 mh3; ln -sf mf3 ms3; echo $(readlink ms3); rm -f missing; mkdir -p rd/sub; echo hi >rd/sub/f; ln -s rd rlink; rm rlink; test -f rd/sub/f && echo KEPT; rm -r rd mf2 mf3 mh3 ms3", "two one mf3 KEPT"),
    ("cd /tmp; mkdir -p dut/s; dd if=/dev/zero of=dut/a bs=1k count=3 2>/dev/null; dd if=/dev/zero of=dut/s/b bs=1k count=2 2>/dev/null; du -sk dut | cut -f1; du -sh dut | cut -f1; df -h / | awk 'NR==1{print $2}'; rm -r dut", "8 8K Size"),
    ("printf 'Alpha\\nbeta\\ngamma\\nalpha beta\\n' >/tmp/gr; grep -ic alpha /tmp/gr; grep -nE '^(beta|gamma)$' /tmp/gr | tr '\\n' ,; grep -v -F alpha /tmp/gr | wc -l; grep -e beta -e gamma /tmp/gr | wc -l; grep -q nomatch /tmp/gr; echo $?; rm /tmp/gr", "2 2:beta,3:gamma,3 3 1"),
    ("vsettings get timezone; vsettings set scale 2; vsettings get scale; TZ=Asia/Shanghai date -d @0 +%H:%M; vsettings tz Asia/Tokyo; date -d @0 +%H:%M; vsettings tz UTC; ls /usr/share/vos/wallpapers | wc -l", "UTC 2 08:00 09:00 4"),
    ("printf 'a\\n\\n\\nb' >c1; cat -n c1; cat -sE c1; cat - c1 </dev/null | wc -c", " 1 a 2 3 4 ba$ $ b5"),
    ("seq 20 | tail -n +19; seq 9 | head -n -7; seq 9 | tail -c 4; head -c 3 /etc/hostname | wc -c", "19 20 1 2 8 9 3"),
    ("(seq 2 >f1; sleep 0.3; echo 3 >>f1) & sleep 0.1; timeout 2 tail -n 1 -f f1; echo $?", "2 3 143"),
    ("cat nofile 2>&1; echo $?; ls -z 2>&1 | head -1; mkdir /etc 2>&1", "cat: nofile: No such file or directory 1 ls: unknown option '-z' mkdir: /etc: File exists"),
    ("mkdir -p -m 700 m/n; ls -ld m/n | cut -c1-10; touch -d '2001-02-03 04:05' m/f; ls -l m/f | awk '{print $6, $7, $8}'", "drwx------ Feb 3 2001"),
    ("ls -l /dev/null | cut -c1-10; ls -1t m; ls -C /etc/host* | wc -l; ls -R m | tr '\\n' ,", "crw-rw-rw- n f 1 m:,f,n,,m/n:,"),
    ("echo t | tee t1 | tee -a t1; cat t1; printf 'a\\nA\\nb\\n' | uniq -ic; tree m | tail -1", "t t t 2 a 1 b 1 directories, 1 files"),
    ("type -t complete compgen; compgen -c vlang | sort -u", "builtin builtin vlang_hello vlang_tool vlangc"),
]
BASH_COMMANDS = [(PROMPT, "stty -echo; bind 'set enable-bracketed-paste off'; set +o history\n"), (PROMPT, "")] + [
    f"echo \"<{i}:\"$({cmd.replace(chr(10), ' ')})\":{i}>\"" for i, (cmd, _) in enumerate(BASH_CHECKS)
] + ["exit"]
BASH_REQUIRED = [f"<{i}:{want}:{i}>" for i, (_, want) in enumerate(BASH_CHECKS)]

MM_COMMANDS = ["mm_test", "asid_test", "huge_test", "swap_test", "oom_test", "exit"]
MM_REQUIRED = ["[TEST] mm_test: PASS", "[TEST] asid_test: PASS", "[TEST] huge_test: PASS",
               "[TEST] swap_test: PASS", "[TEST] oom_test: PASS"]

PTY_COMMANDS = ["pty_test", "exit"]
PTY_REQUIRED = ["[TEST] pty_test: PASS"]
TIMER_COMMANDS = ["timer_test", "exit"]
TIMER_REQUIRED = ["[TEST] timer_test: PASS"]
UNIX_COMMANDS = ["unix_test", "exit"]
UNIX_REQUIRED = ["[TEST] unix_test: PASS"]
# Rust's std on vOS (user/apps/rust_test): files, threads, processes, sockets, unwinding
RUST_COMMANDS = ["rust_test", "exit"]
RUST_REQUIRED = ["[TEST] rust_test: PASS (9 checks)"]

# rustc and cargo on vOS itself (make RUST_NATIVE=1, the default): rustc compiles a file, then
# cargo builds and tests /usr/share/vos/rust_demo (a build script, a procedural macro that rustc
# loads as a shared library, threads) offline. Markers are split with "" so that the echoed
# command lines cannot match them.
RUST_HOST = f"{ARCH}-vos-linux-musl"
RUSTC_COMMANDS = [
    (PROMPT, "rustc -vV | grep -q 'host: " + RUST_HOST + "' && echo RC1=ho\"\"st\n"),
    (PROMPT, "printf 'fn main() { println!(\"RC2={}\", 6 * 7); }\\n' > /tmp/h.rs && rustc -O /tmp/h.rs -o /tmp/h && /tmp/h\n"),
    (PROMPT, "cp -r /usr/share/vos/rust_demo /tmp/rd && cd /tmp/rd && cargo build --offline --release -q && ./target/release/rust_demo\n"),
    (PROMPT, "cargo test --offline -q 2>&1 | grep -q 'test result: ok. 1 passed' && echo RC3=te\"\"sted; cd /\n"),
    (PROMPT, "exit\n"),
]
RUSTC_REQUIRED = ["RC1=host", "RC2=42", "hello from rust_demo, built on vOS", f"target {RUST_HOST} vendor vos",
                  "sum 500500", "rust_demo: OK", "RC3=tested"]

# fish 3.7 as an interactive shell: its prompt is "F> " so every step can wait for it.
FISH_PROMPT = "F> "
FISH_COMMANDS = [
    (PROMPT, "fish -C 'function fish_prompt; echo -n \"F> \"; end; set -g fish_greeting'\n"),
    (FISH_PROMPT, "echo R1=(math 6 \\* 7)\n"),
    (FISH_PROMPT, "function hi; echo R2=hi-$argv; end; hi there\n"),
    (FISH_PROMPT, "set -U fish_smoke_uv 42; fish -c 'echo R3=$fish_smoke_uv'\n"),
    (FISH_PROMPT, "begin; echo a; echo b; end | string join , | read joined; echo R4=$joined\n"),
    (FISH_PROMPT, "set l (seq 5); echo R5=(string join - $l[2..3] (count $l))\n"),
    (FISH_PROMPT, "string match -rq '(?<num>\\d+)' abc123; echo R6=$num\n"),
    (FISH_PROMPT, "complete -C'fish_ind'; complete -C'ls /usr/sh'\n"),
    ("/usr/share/", "abbr -a gs git status; abbr --show | string match -q '*gs*'; and echo R7=abbr\n"),
    # Job control. Each signal is sent only once its target prints something, since
    # fish hands the terminal to a resumed job only after announcing it.
    (FISH_PROMPT, "kernel_test hold\n"),
    ("holding", "\x1a"),
    (FISH_PROMPT, "jobs -q; and echo R8=stopped\n"),
    (FISH_PROMPT, "bg %1\n"),
    (FISH_PROMPT, "kill -INT %1; wait; echo R9=(jobs | count)\n"),
    (FISH_PROMPT, "sh -c 'echo st\"\"arted; sleep 1; echo R10=re\"\"sumed'\n"),
    ("started", "\x1a"),
    (FISH_PROMPT, "fg\n"),
    ("R10=resumed", ""),
    (FISH_PROMPT, "kernel_test spin\n"),
    ("spinning", "\x03"),
    (FISH_PROMPT, "echo R15=$status\n"),
    (FISH_PROMPT, "cd /tmp; echo R11=(prompt_pwd)(pwd)\n"),
    (FISH_PROMPT, "echo 'if true;echo x;end' | fish_indent | string trim | string join ' ' | read ind; echo R12=$ind\n"),
    (FISH_PROMPT, "ls /usr/sh\t"),
    ("share/", "\n"),
    (FISH_PROMPT, "echo R13=$history[1]\n"),
    (FISH_PROMPT, "exit\n"),
    (PROMPT, "fish -c 'echo R14=$fish_smoke_uv; history search --max 1 R1= | cat'\n"),
    (PROMPT, "exit\n"),
]
FISH_REQUIRED = [
    "R1=42", "R2=hi-there", "R3=42", "R4=a,b", "R5=2-3-5", "R6=123", "fish_indent", "R7=abbr",
    "R8=stopped", "R9=0", "R10=resumed", "R15=130", "R11=/tmp/tmp", "R12=if true echo x end", "R13=ls /usr/share/",
    "R14=42", "echo R1=(math 6",
]

# clang and clang++ on vOS. Compiling C++ with the standard library takes about 20 s in QEMU.
CLANG_COMMANDS = [
    (PROMPT, "printf '#include <stdio.h>\\n#include <math.h>\\nint main(void) { printf(\"K1=%%d\\\\n\", (int)sqrt(1764.0)); }\\n' > /tmp/k1.c"
             " && clang -O2 -Wall -Werror /tmp/k1.c -o /tmp/k1 -lm && /tmp/k1\n"),
    (PROMPT, "printf '%s\\n' '#include <iostream>' '#include <map>' '#include <stdexcept>' '#include <string>' "
             "'int main() { std::map<std::string, int> m{{\"a\", 1}};' "
             "'  try { throw std::runtime_error(\"thrown\"); } catch (const std::exception &e) { m[e.what()] = 2; }' "
             "'  std::cout << \"K2=\" << m.size() << m[\"thrown\"] << std::endl; }' > /tmp/k2.cpp"
             " && clang++ -std=c++20 -O1 /tmp/k2.cpp -o /tmp/k2 && /tmp/k2\n"),
    (PROMPT, "mkdir -p /tmp/k3 && cd /tmp/k3 && printf 'int add(int a, int b) { return a + b; }\\n' > add.c && "
             "printf 'int add(int, int);\\nint printf(const char *, ...);\\nint main(void) { printf(\"K3=%%d\\\\n\", add(40, 2)); }\\n' > main.c && "
             "printf 'k3: main.o add.o\\n\\t$(CC) -o $@ $^\\n%%.o: %%.c\\n\\t$(CC) -c -O2 $<\\n' > Makefile && make -s && ./k3; cd\n"),
    # gdb on a program built with debug information: a breakpoint, a backtrace, and stepping.
    (PROMPT, "printf 'int sq(int x)\\n{\\n    return x * x;\\n}\\nint main(int argc, char **argv)\\n{\\n    int r = sq(argc + 2);\\n    return r;\\n}\\n' > /tmp/k4.c"
             " && clang -g -O0 /tmp/k4.c -o /tmp/k4 && gdb -q -batch -ex 'break sq' -ex run -ex bt -ex finish -ex next "
             "-ex 'print r' -ex stepi -ex continue --args /tmp/k4 a b > /tmp/k4.out 2>&1; "
             "grep -q 'Breakpoint 1, sq (x=5) at /tmp/k4.c:3' /tmp/k4.out && grep -q '^#1 .* in main (argc=3' /tmp/k4.out && "
             "grep -q 'Value returned is .* = 25' /tmp/k4.out && grep -q 'exited with code 031' /tmp/k4.out && "
             "! grep -q 'could not convert' /tmp/k4.out && echo K4=g\"\"db\n"),
    # Dynamic linking: programs link libc.so and libc++.so.1 by default, -static still works, and
    # a shared library built on vOS loads from LD_LIBRARY_PATH.
    (PROMPT, "cd /tmp && printf 'int k5(void) { return 42; }\\n' > k5lib.c && clang -O2 -fPIC -shared k5lib.c -o libk5.so && "
             "printf 'int printf(const char *, ...);\\nint k5(void);\\nint main(void) { printf(\"K5=%%d\\\\n\", k5()); }\\n' > k5.c && "
             "clang -O2 k5.c -L. -lk5 -o k5 && clang -static -O2 /tmp/k1.c -o k1s -lm && "
             "ldd /tmp/k2 | grep -q 'libc++.so.1 => /usr/lib/libc++.so.1' && ldd /tmp/k1 | grep -q libc.so && "
             "! ldd k1s > /dev/null 2>&1 && ./k1s | grep -q K1=42 && /usr/vos/bin/dyn_test | grep -q PASS && "
             "LD_LIBRARY_PATH=/tmp ./k5; cd\n"),
    # Precompiled libc++ headers (-include-pch) for both default (-O0) and -O2 builds.
    (PROMPT, "printf '%s\\n' '#include <iostream>' '#include <string>' '#include <vector>' "
             "'int main() { std::vector<std::string> v{\"pch0\", \"pch2\"}; std::cout << \"K6=\" << v[0] << std::endl; }' > /tmp/k6.cpp && "
             "clang++ -include-pch /usr/include/c++/v1/vos_std.hpp.pch /tmp/k6.cpp -o /tmp/k6 && /tmp/k6 && "
             "clang++ -O2 -include-pch /usr/include/c++/v1/vos_std.O2.hpp.pch /tmp/k6.cpp -o /tmp/k7 && "
             "/tmp/k7 | sed 's/K6=pch0/K7=pch2/'\n"),
    (PROMPT, "exit\n"),
]
CLANG_REQUIRED = ["K1=42", "K2=22", "K3=42", "K4=gdb", "K5=42", "K6=pch0", "K7=pch2"]
SLOW_GROUPS = {"rustc": (300.0, 900.0), "clang": (300.0, 120.0), "gui": (300.0, 120.0), "betterfly": (300.0, 120.0), "gpu-desktop": (300.0, 120.0), "conform": (300.0, 120.0)}  # Boot and idle limits in seconds

# Everyday tools; markers are split with "" so the echoed command line cannot match them. Vim edits a vLang file on the console: the plugin indents it and highlights it.
TOOLS_COMMANDS = [
    (PROMPT, "vim -N /tmp/edit.vl\n"),
    ('"/tmp/edit.vl"', "ifunc main() -> int {\nreturn 0;\n}\x1b:wq\n"),
    (PROMPT, "[ \"$(sed -n 2p /tmp/edit.vl)\" = '    return 0;' ] && [ \"$(sed -n 3p /tmp/edit.vl)\" = '}' ] && echo T1=inden\"\"ted\n"),
    (PROMPT, "vim -N -u /usr/share/vim/vimrc -i NONE -es -c 'edit /tmp/edit.vl' "
             "-c 'call writefile([&ft, synIDattr(synID(1,1,1),\"name\"), synIDattr(synID(1,6,1),\"name\"), "
             "synIDattr(synID(1,16,1),\"name\"), synIDattr(synID(2,5,1),\"name\")], \"/tmp/syn\")' -c 'qa!' </dev/null; "
             "echo T2=$(cat /tmp/syn | tr '\\n' ,)\n"),
    (PROMPT, "printf 'hi' | xxd | grep -q 6869 && echo T3=x\"\"xd; vi --version | grep -q 'VIM - Vi IMproved' && echo T4=v\"\"i\n"),
    (PROMPT, "mkdir -p /tmp/www && echo T5=ser\"\"ved > /tmp/www/index.html && httpd -p 127.0.0.1:8080 -h /tmp/www && "
             "wget -q -O - http://127.0.0.1:8080/index.html; kill $(pidof httpd)\n"),
    (PROMPT, "lsof -p $$ | grep -q /dev/console && echo T6=ls\"\"of; script -qc 'tty' /dev/null | grep -q /dev/pts/ && echo T7=scr\"\"ipt\n"),
    (PROMPT, "strace -f -o /tmp/st sh -c 'cat /etc/hostname > /dev/null' && [ $(grep -c 'execve(' /tmp/st) -ge 2 ] && "
             "grep -q 'openat(AT_FDCWD, \"/etc/hostname\", O_RDONLY' /tmp/st && grep -q '+++ exited with 0 +++' /tmp/st && echo T10=str\"\"ace\n"),
    (PROMPT, "printf abc | sha3sum -a 256 | grep -q '^3a985da7' && echo T8=sh\"\"a3; echo x | ts '%Y' | grep -q '^20[0-9][0-9] x' && echo T9=t\"\"s\n"),
    (PROMPT, "exit\n"),
]
TOOLS_REQUIRED = ["T10=strace", "T5=served", "T6=lsof", "T7=script", "T8=sha3", "T9=ts", "T1=indented", "T2=vlang,vlangKeyword,vlangFunction,vlangType,vlangStatement,", "T3=xxd", "T4=vi"]

# GNU make, tmux, and htop. Markers are split with "" so the echoed command line cannot match them.
# A host HTTP server that the guest reaches at 10.0.2.2, for downloads over the external TCP path.
HTTP_BLOB = hashlib.sha256(b"vOS").digest() * (6 << 20 >> 5)  # 6 MiB
HTTP_SHA = hashlib.sha256(HTTP_BLOB).hexdigest()
_http_port = []


def http_port() -> int:
    if not _http_port:
        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.send_header("Content-Length", str(len(HTTP_BLOB)))
                self.end_headers()
                self.wfile.write(HTTP_BLOB)

            def log_message(self, *args):
                pass

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        _http_port.append(server.server_address[1])
    return _http_port[0]


EXTRAS_COMMANDS = [
    # DHCP through a packet socket configures eth0 and the default route again.
    (PROMPT, "udhcpc -i eth0 -q -n -t 3 -T 1 2>&1 | grep -q 'lease of 10.0.2.15' && route -n | grep -q '^0.0.0.0 *10.0.2.2 ' && "
             "ifconfig eth0 | grep -q 'inet addr:10.0.2.15' && echo X13=dh\"\"cp\n"),
    # Mounts, df, device nodes, inotifyd, and setarch -R from the shell
    (PROMPT, "mkdir -p /tmp/mnt && mount -t tmpfs -o mode=700 scratch /tmp/mnt && mount | grep -q 'scratch on /tmp/mnt type tmpfs (rw)' && "
             "df /tmp/mnt | grep -q '^scratch .* /tmp/mnt$' && (inotifyd - /tmp/mnt:n > /tmp/inot.log &) && sleep 1 && "
             "touch /tmp/mnt/z && sleep 1 && pkill inotifyd && grep -q 'n.*/tmp/mnt.*z' /tmp/inot.log && umount /tmp/mnt && "
             "! test -e /tmp/mnt/z && mknod /tmp/nn c 1 3 && echo x > /tmp/nn && rm /tmp/nn && "
             "a=$(setarch linux64 -R /usr/vos/bin/dyn_test layout) && test \"$a\" = \"$(linux64 -R /usr/vos/bin/dyn_test layout)\" && "
             "echo X14=mo\"\"unt\n"),
    # System V IPC through ipcs and ipcrm; affinity and real-time policy through taskset and chrt
    (PROMPT, "kernel_test ipcobjs && ipcs -m | grep -q '^0x00001234 ' && ipcs -q | grep -q '^0x00001235 ' && "
             "ipcs -s | grep -q '^0x00001236 .* 3 *$' && ipcrm -M 0x1234 -Q 0x1235 -S 0x1236 && ! ipcs | grep -q 0x0000123 && "
             "taskset -c 0 sh -c 'taskset -p $$' | grep -q 'mask: 1$' && chrt -f 10 sh -c 'chrt -p $$' | grep -q SCHED_FIFO && "
             "echo X15=i\"\"pc\n"),
    # wget a large file from the host over the external TCP stack.
    (PROMPT, lambda _: f"wget -q -O /tmp/big http://10.0.2.2:{http_port()}/big && sha256sum /tmp/big; rm -f /tmp/big\n"),
    # make: variables, a pattern rule whose recipe runs clang, and automatic variables.
    (PROMPT, "mkdir -p /tmp/mk && cd /tmp/mk && printf 'int seven(void) { return 7; }\\n' > seven.c && "
             "printf 'CC = clang\\nCFLAGS = -O1\\nOBJS = seven.o\\n%%.o: %%.c\\n\\t$(CC) $(CFLAGS) -c $< -o $@\\n"
             "all: $(OBJS)\\n\\t@echo X1=$(words $^)-$(CC)\\n' > Makefile && make && "
             "make -q seven.o && od -An -tx1 -N4 seven.o | grep -q '7f 45 4c 46' && echo X2=up\"\"to\"\"date; cd /\n"),
    # tmux: a detached session runs a command typed with send-keys; capture-pane shows its output.
    (PROMPT, "tmux new-session -d -s w -x 80 -y 24 && tmux send-keys -t w 'echo pa\"\"ne-(math 6 \\* 7)' Enter && "
             "for i in 1 2 3 4 5 6 7 8 9 10; do tmux capture-pane -p -t w | grep -q pane-42 && break; sleep 1; done; "
             "tmux capture-pane -p -t w | grep -q '^pane-42$' && echo X3=tm\"\"ux\n"),
    (PROMPT, "tmux ls | grep -q '^w: 1 windows' && echo X4=li\"\"st; tmux kill-server; sleep 1; "
             "tmux ls 2>/dev/null || echo X5=ki\"\"lled\n"),
    # htop: the version, then its screen in a tmux pane, which must list processes from /proc.
    (PROMPT, "htop --version | grep -q '^htop 3.3.0' && echo X6=ver\"\"sion\n"),
    (PROMPT, "tmux new-session -d -s h -x 100 -y 30 htop && "
             "for i in 1 2 3 4 5 6 7 8 9 10; do tmux capture-pane -p -t h > /tmp/h.txt; grep -q /sbin/launchd /tmp/h.txt && break; sleep 1; done; "
             "tmux has-session -t h && grep -q 'PID USER' /tmp/h.txt && grep -q 'Tasks: [1-9]' /tmp/h.txt && "
             "grep -q /sbin/launchd /tmp/h.txt && echo X7=ht\"\"op; tmux kill-server\n"),
    # htop on the console itself; it ends on SIGTERM without crashing.
    (PROMPT, "timeout 2 htop; echo X8=rc$?\n"),
    # tmux attached to the console: split the window, detach, attach again, and close both panes.
    # The right pane hands the last check to the left one, since input typed while a pane closes is lost.
    (PROMPT, "tmux new-session -s a\n"),
    ("[a] 0:", "echo X9=(math 6 \\* 7)\n"),  # Panes run fish, the login shell
    ("X9=42", "tmux split-window -h; tmux list-panes | wc -l | sed 's/^/X10=/'\n"),
    ("X10=2", "\x02d"),
    ("[detached (from session a)]", "tmux attach -t a\n"),
    ("[a] 0:", "tmux send-keys -t :.0 'sleep 1; echo X11=$(tmux list-panes | wc -l)' Enter; exit\n"),
    ("X11=1", "exit\n"),
    ("[exited]", "echo X12=rc$?\n"),
    ("X12=rc0", "exit\n"),
]
EXTRAS_REQUIRED = [
    HTTP_SHA, "X13=dhcp", "X14=mount", "X15=ipc", "X1=1-clang", "X2=uptodate", "X3=tmux", "X4=list", "X5=killed", "X6=version", "X7=htop", "X8=rc0", "X9=42", "X10=2", "[detached (from session a)]", "X11=1", "[exited]", "X12=rc0"]

# Accounts: adduser and chpasswd, who may read and signal what, su with passwords, passwd, and
# telnet logins. telnetd listens on the guest's loopback address only: logins go through
# `telnet 127.0.0.1` inside the guest, and the host, through QEMU's port forwarding, gets no prompt.


def telnet_refused(port: int) -> bool:
    """True if telnetd gives the host no login prompt through the forwarded port."""
    got = b""
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=5) as conn:
            conn.settimeout(1)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and b"login: " not in got:
                try:
                    data = conn.recv(4096)
                except socket.timeout:
                    continue
                if not data:
                    break  # The guest refused the connection, and QEMU closed it
                got += data
    except OSError:
        return True
    return b"login: " not in got


USERS_COMMANDS = [
    (PROMPT, "adduser -D alice && echo alice:secret | chpasswd && grep -q '^alice:[$]6[$]' /etc/shadow && "
             "grep '^alice:' /etc/passwd | cut -d: -f6,7 | sed 's/^/U1=/'; stat -c %U /home/alice | sed 's/^/U2=/'\n"),
    (PROMPT, "id alice | sed 's/^/U14=/'\n"),  # After vos (1000), with a group of her own
    (PROMPT, "stat -c '%A %U' /etc/shadow /bin/busybox | tr '\\n' ' ' | sed 's/^/U3=/'; echo\n"),
    # alice may not read the shadow file, write into vos's home, signal init, or see where init runs.
    (PROMPT, "su -s /bin/sh -c 'cat /etc/shadow 2>/dev/null || echo U4=no\"\"shadow; "
             "touch /home/vos/x 2>/dev/null || echo U5=no\"\"write; kill -0 1 2>/dev/null || echo U6=no\"\"kill; "
             "readlink /proc/1/exe || echo U7=no\"\"exe; readlink /proc/self/exe | sed s/^/U8=/' alice\n"),
    # su from an ordinary user asks for the password.
    (PROMPT, "su - vos\n"),
    (USER_PROMPT, "su -c 'id -un | sed s/^/U9=/' alice\n"),
    ("Password: ", "secret\n"),
    ("U9=alice", "su -c true alice\n"),
    ("Password: ", "wrong\n"),
    ("incorrect password", "exit\n"),
    # alice changes her password, which telnet logins then need.
    (PROMPT, "su - alice\n"),
    (USER_PROMPT, "passwd\n"),
    ("Old password: ", "secret\n"),
    ("New password: ", "Sunny-Day-42\n"),
    ("Retype password: ", "Sunny-Day-42\n"),
    ("changed by alice", "exit\n"),
    (PROMPT, "telnet 127.0.0.1\n"),
    ("login: ", "alice\n"),
    ("Password: ", "Sunny-Day-42\n"),
    (USER_PROMPT, "echo U12=o\"\"k:(id -un)@(tty); exit\n"),
    ("U12=ok:alice@/dev/pts", ""),
    # The old password is refused; ^] and e leave the telnet client.
    (PROMPT, "telnet 127.0.0.1\n"),
    ("login: ", "alice\n"),
    ("Password: ", "secret\n"),
    ("Login incorrect", "\x1d"),
    ("Console escape", "e"),
    (PROMPT, "echo U13=refu\"\"sed\n"),
    (PROMPT, lambda port: "echo U18=" + ('clo""sed' if telnet_refused(port) else "open") + "\n"),
    ("U18=", ""),
    # OpenDoas: config check, root nopass, vos (:users) allowed with password, alice denied.
    (PROMPT, "doas -C /etc/doas.conf && doas id -un | sed s/^/U15=/\n"),
    (PROMPT, "su -s /bin/sh -c 'doas id -un 2>/dev/null || echo U16=de\"\"nied' alice\n"),
    (PROMPT, "su - vos\n"),
    (USER_PROMPT, "doas id -un | sed s/^/U17=/\n"),
    ("password: ", "vos\n"),
    ("U17=root", "exit\n"),
    (PROMPT, "deluser --remove-home alice; cat /etc/passwd /etc/shadow /etc/group | grep -c alice | sed s/^/U10=/; "
             "ls /home | tr '\\n' ' ' | sed 's/^/U11=/'; echo\n"),
    (PROMPT, "/usr/vos/bin/session_test\n"),
    (PROMPT, "exit\n"),
]
USERS_REQUIRED = ["U1=/home/alice:/bin/fish", "U2=alice", "U3=-rw------- root -rwsr-xr-x root ", "U4=noshadow",
                  "U5=nowrite", "U6=nokill", "U7=noexe", "U8=/bin/busybox", "U9=alice", "su: incorrect password",
                  "U12=ok:alice@/dev/pts", "U13=refused", "U18=closed", "U10=0", "U11=calc.vl vos ",
                  "U14=uid=1001(alice) gid=1001(alice) groups=1001(alice)",
                  "U15=root", "U16=denied", "U17=root", "[TEST] session_test: PASS"]


# ===== Graphics and input (Phase 20): QEMU gets a GPU, a keyboard, a tablet, and a QMP socket =====
GUI_DEVICES = ["-device", "virtio-gpu-device", "-device", "virtio-keyboard-device",
               "-device", "virtio-tablet-device"]
QMP_PATH = None  # The QMP socket of the QEMU that run_boot() started for a gui group


def qmp(*commands: dict) -> list:
    """Run QMP commands on the current QEMU and return their results."""
    with socket.socket(socket.AF_UNIX) as s:
        s.connect(QMP_PATH)
        f = s.makefile("rw")
        json.loads(f.readline())  # Greeting
        results = []
        for cmd in [{"execute": "qmp_capabilities"}, *commands]:
            f.write(json.dumps(cmd) + "\n")
            f.flush()
            while True:
                reply = json.loads(f.readline())
                if "return" in reply or "error" in reply:
                    break  # Anything else is an asynchronous event
            results.append(reply)
        return results[1:]


def read_ppm(path: str) -> tuple:
    with open(path, "rb") as f:
        data = f.read()
    # P6, width, height, and maxval, each followed by one whitespace byte; split() would also eat
    # pixel bytes that happen to be whitespace.
    fields, at = [], 0
    while len(fields) < 4:
        end = at
        while data[end] not in b" \t\n\r":
            end += 1
        if end > at:
            fields.append(data[at:end])
        at = end + 1
    assert fields[0] == b"P6"
    return int(fields[1]), int(fields[2]), data[at:]


def check_screen(_port: int) -> str:
    """After fbtest draw: the quadrants it drew must be on the display."""
    shot = os.path.join(os.path.dirname(QMP_PATH), "screen.ppm")
    reply = qmp({"execute": "screendump", "arguments": {"filename": shot}})[0]
    if "error" in reply:
        return f"echo SHOT=error:{reply['error'].get('desc', '').replace(' ', '_')}\n"
    w, h, pixels = read_ppm(shot)
    def at(x, y):
        i = (y * w + x) * 3
        return tuple(pixels[i:i + 3])
    want = {(w // 4, h // 4): (255, 0, 0), (3 * w // 4, h // 4): (0, 255, 0),
            (w // 4, 3 * h // 4): (0, 0, 255), (3 * w // 4, 3 * h // 4): (255, 255, 255),
            (0, 0): (128, 128, 128)}
    bad = [f"{x},{y}={at(x, y)}" for (x, y), rgb in want.items() if at(x, y) != rgb]
    return f"echo SHOT={'$((40+2))' if not bad else 'bad:' + ';'.join(bad).replace(' ', '')} {w}x{h}\n"


def check_sdl_screen(_port: int) -> str:
    """After sdl_demo: it leaves the whole screen in its background color."""
    shot = os.path.join(os.path.dirname(QMP_PATH), "sdl.ppm")
    reply = qmp({"execute": "screendump", "arguments": {"filename": shot}})[0]
    if "error" in reply:
        return "echo SDLSHOT=error\n"
    w, h, pixels = read_ppm(shot)
    spots = [(10, 10), (w // 2, h // 2), (w - 5, h - 5)]
    bad = [f"{x},{y}={tuple(pixels[(y * w + x) * 3:(y * w + x) * 3 + 3])}".replace(" ", "") for x, y in spots
           if tuple(pixels[(y * w + x) * 3:(y * w + x) * 3 + 3]) != (0x20, 0x40, 0x80)]
    return f"echo SDLSHOT={'$((40+2))' if not bad else 'bad:' + ';'.join(bad)}\n"


SDL_HELLO = [  # Written line by line with echo, so no line may hold a single quote
    "#include <SDL.h>",
    "#include <stdio.h>",
    "int main(void) {",
    "    if (SDL_Init(SDL_INIT_VIDEO) != 0) return 1;",
    "    printf(\"HELLO=%s%c\", SDL_GetCurrentVideoDriver(), 10);",
    "    SDL_Quit();",
    "    return 0;",
    "}",
]


def inject_input(_port: int) -> str:
    """After fbtest input is ready: press and release A, and move the tablet pointer."""
    key = lambda down: {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "a"}}}
    qmp({"execute": "input-send-event", "arguments": {"events": [key(True)]}},
        {"execute": "input-send-event", "arguments": {"events": [key(False)]}},
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "abs", "data": {"axis": "x", "value": 16384}},
            {"type": "abs", "data": {"axis": "y", "value": 8192}}]}})
    return ""


# The window server (Phase 20 step 3). wsdemo's first window has its content at (52, 62), 320x200.
def _screen() -> tuple:
    shot = os.path.join(os.path.dirname(QMP_PATH), "ws.ppm")
    qmp({"execute": "screendump", "arguments": {"filename": shot}})
    w, _h, pixels = read_ppm(shot)
    return lambda x, y: "%02x%02x%02x" % tuple(pixels[(y * w + x) * 3:(y * w + x) * 3 + 3])


def _screen_until(ready) -> tuple:
    """Screendumps until ready(at) holds, for up to 5 s: QEMU's screendump can trail the display."""
    for _ in range(20):
        at = _screen()
        if ready(at):
            break
        time.sleep(0.25)
    return at


# The light appearance's blue accent (theme.vl), which Visor's controls fill with
ACCENT = "2474f5"


def todo_shot(_port: int) -> str:
    """visor_todo's window once its test has added two items and ticked one: a checked box and the
    Add button in the accent colour. With VOS_SMOKE_SHOTS set, the screen is kept as todo.ppm."""
    def has(at, color):
        return any(at(x, y) == color for x in range(0, 1280, 4) for y in range(0, 800, 4))
    _screen_until(lambda at: has(at, ACCENT))
    time.sleep(2.5)         # the test types and ticks 0.8 s after start
    at = _screen_until(lambda at: has(at, ACCENT))
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "todo.ppm"))
    return f"echo TODOSHOT={'ok' if has(at, ACCENT) else 'missing'}\n"


def prefs_shot(_port: int) -> str:
    """vprefs on Visor, once its test has gone through the panes and left the Appearance pane:
    the sidebar grey and the window background. With VOS_SMOKE_SHOTS set, kept as prefs.ppm."""
    def has(at, color):
        return any(at(x, y) == color for x in range(0, 1280, 4) for y in range(0, 800, 4))
    time.sleep(1.5)
    at = _screen_until(lambda at: has(at, "e8e8ec") and has(at, "f3f3f5"))
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "prefs.ppm"))
    ok = "ok" if has(at, "e8e8ec") and has(at, "f3f3f5") else "missing"
    return f"echo PREFSSHOT={ok}\n"


def files_shot(_port: int) -> str:
    """Files showing a folder of each kind: kept as files.ppm for review; stops the server."""
    time.sleep(1)
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        _screen()
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "files.ppm"))
    return "kill %1; wait\n"


def kit_shot(_port: int) -> str:
    """visor_kitdemo's window: its sidebar grey and the accent of the selected row and Save button.
    With VOS_SMOKE_SHOTS set to a directory, the screen is kept there as kitdemo.ppm."""
    def has(at, color):
        return any(at(x, y) == color for x in range(0, 1280, 4) for y in range(0, 800, 4))
    at = _screen_until(lambda at: has(at, "e8e8ec") and has(at, ACCENT))
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "kitdemo.ppm"))
    ok = "ok" if has(at, "e8e8ec") and has(at, ACCENT) else "missing"
    return f"echo KITSHOT={ok}\n"


def vview_menu(_port: int) -> str:
    """vview on Visor: a right click on the picture opens its context menu; Actual Size, the first
    item, is chosen with a left click."""
    sun = "ffe2a8"
    at = _screen_until(lambda at: any(at(x, y) == sun for x in range(0, 1280, 4) for y in range(30, 760, 4)))
    hits = [(x, y) for y in range(30, 760, 4) for x in range(0, 1280, 4) if at(x, y) == sun]
    if not hits:
        return "echo VVIEW=nowindow\n"
    x, y = hits[len(hits) // 2]
    qmp(_pointer(x, y))
    time.sleep(0.3)
    qmp(_events({"type": "btn", "data": {"down": True, "button": "right"}}))
    qmp(_events({"type": "btn", "data": {"down": False, "button": "right"}}))
    time.sleep(1.5)
    # The menu opens with its top left at the pointer; its first row is 5 + 22 / 2 below
    qmp(_pointer(x + 30, y + 16))
    time.sleep(0.3)
    qmp(_button(True), _button(False))
    return ""


def _events(*events: dict) -> dict:
    return {"execute": "input-send-event", "arguments": {"events": list(events)}}


def _pointer(x: int, y: int) -> dict:
    # The tablet's 0..32767 cover the 1280x800 display
    return _events({"type": "abs", "data": {"axis": "x", "value": x * 32767 // 1279}},
                   {"type": "abs", "data": {"axis": "y", "value": y * 32767 // 799}})


def _button(down: bool, button: str = "left") -> dict:
    return _events({"type": "btn", "data": {"down": down, "button": button}})


def _drag(start: tuple, end: tuple, steps: int = 8) -> None:
    moves = [_pointer(start[0] + (end[0] - start[0]) * i // steps, start[1] + (end[1] - start[1]) * i // steps)
             for i in range(1, steps + 1)]
    for cmd in [_pointer(*start), _button(True), *moves, _button(False)]:
        qmp(cmd)
        time.sleep(0.03)


def ws_shot(_port: int) -> str:
    """A window with wsdemo's color, its title bar, and the wallpaper around it."""
    at = _screen_until(lambda at: at(60, 70) == "336699")
    # The frame number in white DejaVu Sans, anti-aliased, 8 pixels above the content's bottom
    label = sum(min(bytes.fromhex(at(x, y))) >= 0xd0 for x in range(60, 220) for y in range(228, 256))
    return f"echo WSSHOT content={at(60, 70)} title={at(100, 50)} bg={at(5, 5)} " \
           f"label={'text' if label > 40 else label}\n"


def ws_click(_port: int) -> str:
    key = lambda down: {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "a"}}}
    qmp(_pointer(150, 150), _button(True), _button(False), _events(key(True)), _events(key(False)))
    return ""


def ws_move(_port: int) -> str:
    """Drag the title bar by (200, 200); the content follows."""
    _drag((200, 50), (400, 250))   # Clear of the title bar buttons on the left
    at = _screen_until(lambda at: at(260, 270) == "336699" and at(60, 70) != "336699")
    old = "wallpaper" if at(60, 70) != "336699" else "window"
    return f"echo WSMOVED old={old} new={at(260, 270)}\n"


def ws_resize(_port: int) -> str:
    """Drag the bottom right corner by (100, 50), from just inside its visible curve (the frame
    ends at (572, 462) with 22-point corners), which only a shape-following resize band takes."""
    _drag((566, 456), (666, 506))
    return ""


def ws_close(_port: int) -> str:
    at = _screen_until(lambda at: at(660, 500) == "336699" and at(690, 530) != "336699")
    inside = at(660, 500)
    outside = "wallpaper" if at(690, 530) != "336699" else "window"
    # The close button, the first on the left of the moved window's title bar
    qmp(_pointer(266, 248), _button(True), _button(False))
    return f"echo WSRESIZED inside={inside} outside={outside}\n"


def ws_gone(_port: int) -> str:
    """The closed window leaves the display."""
    at = _screen_until(lambda at: at(300, 300) != "336699")
    return "echo WSGONE=$((40+2))\n" if at(300, 300) != "336699" else "echo WSGONE=stale\n"


_QCODES = {" ": "spc", "\n": "ret", "-": "minus", "/": "slash", ".": "dot"}


def dnd_check(_port: int) -> str:
    """Drag and drop between two windows, then Alt+Tab back to the one below."""
    src, dst = "cc5500", "00aa55"
    at = _screen_until(lambda at: at(5, 5) and any(at(x, y) == dst for x in range(0, 1280, 8) for y in range(30, 700, 8)))
    sp = [(x, y) for y in range(30, 700, 2) for x in range(0, 1280, 2) if at(x, y) == src]
    dp = [(x, y) for y in range(30, 700, 2) for x in range(0, 1280, 2) if at(x, y) == dst]
    if not sp or not dp:
        return f"echo DND=nowindows:{len(sp)},{len(dp)}; echo DNDDONE\n"
    sx, sy = sp[0][0] + 6, sp[0][1] + 6
    # The press raises the source, so aim at the target's bottom right, which the source leaves bare
    tx, ty = max(dp, key=lambda p: p[0] + p[1])
    tx, ty = tx - 12, ty - 12
    # Slowly, so the press is still held when the program asks for the drag
    qmp(_pointer(sx, sy))
    time.sleep(0.3)
    qmp(_button(True))
    time.sleep(0.3)
    for i in range(1, 4):
        qmp(_pointer(sx + 4 * i, sy + 4 * i))
        time.sleep(0.3)
    for i in range(1, 9):
        qmp(_pointer(sx + 12 + (tx - sx - 12) * i // 8, sy + 12 + (ty - sy - 12) * i // 8))
        time.sleep(0.15)
    time.sleep(0.5)
    qmp(_button(False))
    time.sleep(1.5)
    # Alt+Tab, and letting go: the source window comes up over the target
    # A point of the source's content that the target covers
    hidden = (sp[0][0] + 200, sp[0][1] + 180)
    if at(*hidden) != dst:
        return f"echo ALTTAB=notcovered:{at(*hidden)}; busybox killall wsdemo; sleep 1; echo DNDDONE\n"
    # Alt held while the switcher is up (kept as switcher.ppm for review), then let go
    key = lambda q, down: _events({"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": q}}})
    qmp(key("alt", True))
    qmp(key("tab", True))
    qmp(key("tab", False))
    time.sleep(0.8)
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        _screen()
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "switcher.ppm"))
    qmp(key("alt", False))
    at = _screen_until(lambda at: at(*hidden) == src)
    switched = "raised" if at(*hidden) == src else f"stayed:{at(*hidden)}"
    return f"echo ALTTAB={switched}; busybox killall wsdemo; sleep 1; echo DNDDONE\n"


def _type(text: str) -> None:
    """Types text (lower case letters, digits, and _QCODES) on the virtio keyboard."""
    for c in text:
        q = _QCODES.get(c, c)
        for down in (True, False):
            qmp(_events({"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": q}}}))
        time.sleep(0.02)


def _chord(*qcodes: str) -> None:
    key = lambda q, down: _events({"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": q}}})
    for q in qcodes:
        qmp(key(q, True))
    for q in reversed(qcodes):
        qmp(key(q, False))


def greeter_login(_port: int) -> str:
    """The desktop /etc/rc started shows vgreeter; typing vos's password starts vos's session."""
    time.sleep(2)           # vgreeter has its user list
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        _screen()
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "greeter.ppm"))
    _type("vos\n")
    for _ in range(20):     # The password check and vshell's start take a while under load
        time.sleep(0.5)
    # vsession started fcitx5 in the session, bound as vos's input method; desktop stop ends both
    return ("busybox ps -o user,comm | busybox grep -q 'vos *vshell' && echo GREETER=$((1+1))vos; "
            "busybox grep -q 'vos: bound' /tmp/fcitx5-$(id -u vos).log && echo SESSION_IM=$((2+2)); "
            "desktop stop; echo SESSION_IM_LEFT=$(busybox pidof fcitx5 | wc -w); ls -l /dev/fb0 /dev/input; id vos\n")


def vt_check(_port: int) -> str:
    """vterm shows the red block its program printed, and passes typed keys to the program."""
    def red(at):
        return sum(at(x, y) == "f0605a" for x in range(0, 1280, 4) for y in range(0, 800, 4))
    at = _screen_until(lambda at: red(at) > 40)
    shown = "red" if red(at) > 40 else f"missing:{red(at)}"
    _type("vterm-in\n")
    _chord("ctrl", "d")
    return f"echo VTSHOT={shown}; wait $!; echo VTIN=$(cat /tmp/vtin)\n"


def cube_check(_port: int) -> str:
    """vitra_cube_vl (Vitra, from vLang) draws its orange checker cube in a window."""
    def orange(at):
        n = 0
        for x in range(0, 1280, 3):
            for y in range(0, 800, 3):
                c = at(x, y)
                r, b = int(c[0:2], 16), int(c[4:6], 16)
                n += r > 150 and r - b > 140
        return n
    at = _screen_until(lambda at: orange(at) > 150)
    shown = "orange" if orange(at) > 150 else f"missing:{orange(at)}"
    return f"echo CUBESHOT={shown}; wait $!; vitra_test window 1 && wshello --frames 100\n"


def htop_check(_port: int) -> str:
    """htop in vterm draws its function bar in colour (black on cyan), so ncurses has colour pairs."""
    def cyan(at):
        return sum(at(x, y) == "2fbfcc" for x in range(0, 1280, 2) for y in range(0, 800, 4))
    at = _screen_until(lambda at: cyan(at) > 300)
    shown = "colour" if cyan(at) > 300 else f"missing:{cyan(at)}"
    return f"echo HTOP={shown}; kill $!; wait $! 2>/dev/null; " \
           "vterm -e 'seq 1 100; cat > /tmp/vtpaste' & sleep 3; echo SBREADY\n"


def _wheel_up(steps: int) -> None:
    for _ in range(steps):
        for down in (True, False):
            qmp(_events({"type": "btn", "data": {"down": down, "button": "wheel-up"}}))
        time.sleep(0.05)


def sb_check(_port: int) -> str:
    """Scrollback, selection, and the clipboard: wheel up, double-click a number that is only in
    the scrollback (the screen shows 78-100), and paste it with the middle button into cat."""
    bg = "1c1c1f"

    def corner(at):
        """The top left of the terminal's background, or None while htop's window still shows."""
        if any(at(x, y) == "2fbfcc" for x in range(0, 1280, 8) for y in range(0, 800, 8)):
            return None
        for y in range(0, 800, 4):
            xs = [x for x in range(0, 1280, 4) if at(x, y) == bg]
            if xs:
                return xs[0], y
        return None
    at = _screen_until(lambda at: corner(at) is not None)
    left, top = corner(at) or (0, 0)
    # Step back to the exact edge
    while left > 0 and at(left - 1, top + 8) == bg:
        left -= 1
    while top > 0 and at(left + 8, top - 1) == bg:
        top -= 1
    qmp(_pointer(left + 40, top + 200))
    time.sleep(0.2)
    _wheel_up(2)
    time.sleep(0.5)
    x, y = left + 6, top + 10       # The first cell of the top row
    qmp(_pointer(x, y))
    for _ in range(2):
        qmp(_button(True))
        qmp(_button(False))
        time.sleep(0.05)
    time.sleep(0.3)
    for down in (True, False):
        qmp(_events({"type": "btn", "data": {"down": down, "button": "middle"}}))
    time.sleep(0.5)
    _chord("ctrl", "d")
    _chord("ctrl", "d")
    return "wait $!; v=$(cat /tmp/vtpaste); echo pasted=$v; [ \"$v\" -ge 1 ] && [ \"$v\" -lt 78 ] && " \
           "echo VTPASTE=history; echo SBDONE\n"


def sdl_window_input(_port: int) -> str:
    """sdl_demo in a window on the server: move the pointer into it and press A. It must see the
    pointer in window coordinates."""
    blue = "204080"

    def corner(at):
        for y in range(0, 800, 4):
            xs = [x for x in range(0, 1280, 4) if at(x, y) == blue]
            if xs:
                return xs[0], y
        return None
    at = _screen_until(lambda at: corner(at) is not None)
    left, top = corner(at) or (0, 0)
    while left > 0 and at(left - 1, top + 2) == blue:
        left -= 1
    while top > 0 and at(left + 2, top - 1) == blue:
        top -= 1
    key = lambda down: _events({"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "a"}}})
    qmp(_pointer(left + 100, top + 80))
    time.sleep(0.2)
    qmp(key(True), key(False))
    return ""


def dock_icons() -> int:
    """The icons in the default Dock: /etc/vos/dock.conf's eleven, and Betterfly's when the image
    has it (built for the betterfly group); VOS_DOCK_ICONS says otherwise."""
    if os.environ.get("VOS_DOCK_ICONS"):
        return int(os.environ["VOS_DOCK_ICONS"])
    return 11 + ("betterfly" in sys.argv[3:])


def dock_icon(i: int, pinned: int = 0) -> tuple:
    """The centre of the Dock's icon i, counted from 0, in screen pixels, with `pinned` icons
    (dock_icons() when 0); i = pinned is the Trash, after the separator (15 points) that follows
    the pinned icons."""
    if pinned == 0:
        pinned = dock_icons()
    n = pinned + 1
    width = 2 * 16 + n * 52 + (n - 1) * 13 + 15
    x = (1280 - width) // 2 + 16 + i * 65 + 26
    if i >= pinned:
        x += 15
    return (x, 800 - 84 + 11 + 26)


def launchpad_check(_port: int) -> str:
    """The Launchpad: over the whole screen it dims the desktop and shows the applications with
    white names; Activity Monitor, the first, dragged onto the Dock between Files and Launchpad is
    pinned there; the second icon dropped on the middle of the third makes a folder, which opens
    with a click and closes with Escape; F4 (the shell's shortcut) closes the Launchpad; Ctrl+W
    then closes vclock's window. With VOS_SMOKE_SHOTS set, kept as launchpad.ppm, dockgap.ppm,
    dockadded.ppm, folder.ppm and folderopen.ppm."""
    def names(at):
        # The first row's names, right of where vclock's window (white dial) stands
        return sum(at(x, y) == "ffffff" for x in range(280, 1160) for y in range(192, 214))
    keep = os.environ.get("VOS_SMOKE_SHOTS")

    def shot(name):
        if keep:
            _screen_until(lambda at: True)
            shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, name))

    def drag(a, b, steps):
        moves = [_pointer(a[0] + (b[0] - a[0]) * i // steps, a[1] + (b[1] - a[1]) * i // steps) for i in range(1, steps + 1)]
        for cmd in [_pointer(*a), _button(True), *moves]:
            qmp(cmd)
            time.sleep(0.05)
    at = _screen_until(lambda at: names(at) > 100)
    shown = names(at)
    if keep and shown > 100:
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "launchpad.ppm"))
    # Icons of 71 points in cells of 120 x 113 from 220, 112 on a 1280x800 screen
    def icon(i):
        return (220 + 60 + 120 * i, 112 + 4 + 35)
    fx, fy = dock_icon(0)
    drag(icon(0), (fx + 33, fy), 24)
    time.sleep(0.8)     # the Dock makes room
    shot("dockgap.ppm")
    qmp(_button(False))
    time.sleep(1.5)
    shot("dockadded.ppm")
    drag(icon(1), icon(2), 12)
    time.sleep(0.5)
    qmp(_button(False))
    time.sleep(1.0)
    shot("folder.ppm")
    qmp(_pointer(*icon(1)))
    time.sleep(0.2)
    qmp(_button(True), _button(False))
    time.sleep(1.0)
    shot("folderopen.ppm")
    _chord("esc")
    time.sleep(0.5)
    _chord("f4")
    at = _screen_until(lambda at: names(at) < 10)
    state = ("shown" if shown > 100 else f"none:{shown}") + "," + ("closed" if names(at) < 10 else f"open:{names(at)}")
    time.sleep(1.0)
    _chord("ctrl", "w")
    time.sleep(1.5)
    conf = "$HOME/.config/vos/launchpad.conf"
    return (f"echo LAUNCHPAD={state}; echo DOCKADD=$(grep -c '^vmon|Activity Monitor|vopen /Applications/Monitor.app$' "
            f"$HOME/.config/vos/dock.conf)$(grep -v '^#' $HOME/.config/vos/dock.conf | head -2 | cut -d'|' -f1 | tr '\\n' ,); "
            f"echo LPFOLDER=$(grep -c '^folder|' {conf}),$(grep -v '^#' {conf} | wc -l); echo CTRLW=$(busybox pidof vclock | wc -w); "
            f"rm -f $HOME/.config/vos/dock.conf {conf}; vsettings set dock /etc/vos/dock.conf >/dev/null; "
            f"echo junk > /tmp/junk.txt; vtrash /tmp/junk.txt; echo TRASH\"\"PREP\n")


def trash_check(_port: int) -> str:
    """The Trash: vtrash moves files in (a second of the same name gets " 2"), lists where they
    came from, puts one back and empties it; the Dock's Trash, full with /tmp/junk.txt, empties
    through its menu's Empty Trash and the alert's default button. With VOS_SMOKE_SHOTS set,
    kept as trashmenu.ppm and trashalert.ppm."""
    keep = os.environ.get("VOS_SMOKE_SHOTS")

    def shot(name):
        if keep:
            _screen_until(lambda at: True)
            shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, name))
    time.sleep(2.5)     # the shell looks at the Trash every two seconds
    # The Dock still has Activity Monitor, which launchpad_check pinned
    x, y = dock_icon(dock_icons() + 1, dock_icons() + 1)
    qmp(_pointer(x, y))
    time.sleep(0.3)
    qmp(_button(True, "right"), _button(False, "right"))
    time.sleep(0.8)
    shot("trashmenu.ppm")
    # Empty Trash...: the menu (5 + 22 + 9 + 22 + 5 points) has no room under the pointer and opens
    # above it, so its last row is centred 16 points above the pointer
    qmp(_pointer(x + 30, y - 16))
    time.sleep(0.2)
    qmp(_button(True), _button(False))
    time.sleep(1.0)
    shot("trashalert.ppm")
    _chord("ret")
    time.sleep(1.0)
    h = "HOME=/tmp/th"
    return (f"echo TRASHDOCK=$(vtrash --list | wc -l); mkdir -p /tmp/th; cd /tmp; echo a > tr1; echo b > tr2; "
            f"{h} vtrash tr1 /tmp/tr2; echo a2 > tr1; {h} vtrash tr1; N=$({h} vtrash --list | wc -l); "
            f"O=$({h} vtrash --list | grep -c '/tmp/tr1$'); {h} vtrash --put-back tr2 > /dev/null; B=$(cat /tmp/tr2); "
            f"{h} vtrash --empty; E=$(ls -A /tmp/th/.Trash | wc -l); cd /; echo TRASH=$((N)),$((O)),$B,$((E)); "
            f"kill %1; wait; echo WSEND\n")


def dock_check(_port: int) -> str:
    """The desktop shell: the Dock's Clock icon starts vclock; the yellow title bar button minimizes
    its window, and the Dock shows it again."""
    face = "f3f3f5"     # vclock's background

    def count(at):
        return sum(at(x, y) == face for x in range(0, 1280, 4) for y in range(26, 720, 4))
    # The pinned icons of 52 pt with gaps of 13 and side padding of 16, centred in 1280x800;
    # visible_h = 84, pad_top = 11; Clock is the fourth (after Files, Launchpad and Terminal)
    icon = dock_icon(3)
    time.sleep(1)           # The Dock's first frame reaches the screen
    qmp(_pointer(*icon))
    time.sleep(0.2)
    qmp(_button(True), _button(False))
    for _ in range(4):      # vclock takes a while to start under load
        at = _screen_until(lambda at: count(at) > 300)
        if count(at) > 300:
            break
    shown = count(at)
    top = min((y for y in range(26, 720) for x in range(0, 1280, 2) if at(x, y) == face), default=0)
    left = min((x for x in range(0, 1280) if at(x, top) == face), default=0)
    # The yellow button: the second of the title bar, 34 pixels in and 14 above the content
    qmp(_pointer(left + 34, top - 14))
    time.sleep(0.2)
    qmp(_button(True), _button(False))
    at = _screen_until(lambda at: count(at) < 20)
    hidden = count(at)
    qmp(_pointer(*icon))
    time.sleep(0.2)
    qmp(_button(True), _button(False))
    at = _screen_until(lambda at: count(at) > 300)
    back = count(at)
    state = "minimized,restored" if shown > 300 and hidden < 20 and back > 300 else f"bad:{shown},{hidden},{back}"
    # The system menu: a press on the vOS mark opens it, the pointer over "About vOS" highlights
    # that item, and Escape closes it again
    accent = "2474f5"

    def lit(at):
        return sum(at(x, y) == accent for x in range(0, 300, 2) for y in range(26, 200, 2))
    qmp(_pointer(20, 13))
    time.sleep(0.2)
    qmp(_button(True), _button(False))
    time.sleep(0.5)
    qmp(_pointer(60, 42))
    at = _screen_until(lambda at: lit(at) > 200)
    opened = lit(at)
    qmp(_events({"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": "esc"}}}),
        _events({"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": "esc"}}}))
    at = _screen_until(lambda at: lit(at) < 20)
    closed = lit(at)
    menu = "opened,closed" if opened > 200 and closed < 20 else f"bad:{opened},{closed}"
    # A low-memory notice, as vsession sends it, naming a sleep as the program using the most
    return f"echo DOCK={state} MENU={menu}; sleep 300 & V=$!; wsdemo --memory-low $V:sleep\n"


def memory_alert(_port: int) -> str:
    """The shell's low-memory alert: its blue "Close sleep" button ends the program it names. With
    VOS_SMOKE_SHOTS set to a directory, the screen with the alert is kept there as memalert.ppm."""
    accent = "2474f5"
    pts = []
    for _ in range(4):
        at = _screen_until(lambda at: any(at(x, y) == accent for x in range(0, 1280, 6) for y in range(26, 760, 6)))
        pts = [(x, y) for x in range(0, 1280, 2) for y in range(26, 760, 2) if at(x, y) == accent]
        if len(pts) > 200:
            break
    if len(pts) < 200:
        return f"echo MEMALERT=noalert:{len(pts)}; kill %1; wait; echo WSEND\n"
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "memalert.ppm"))
    xs = sorted(p[0] for p in pts)
    ys = sorted(p[1] for p in pts)
    qmp(_pointer(xs[len(xs) // 2], ys[len(ys) // 2]))
    time.sleep(0.3)
    qmp(_button(True))
    time.sleep(0.1)
    qmp(_button(False))
    at = _screen_until(lambda at: not any(at(x, y) == accent for x in range(0, 1280, 6) for y in range(26, 760, 6)))
    gone = not any(at(x, y) == accent for x in range(0, 1280, 6) for y in range(26, 760, 6))
    return ("sleep 1; kill -0 $V 2>/dev/null && echo MEMALERT=alive || echo MEMALERT=closed" + (",gone" if gone else ",shown")
            + "; vnotify --app Smoke 'Build finished' 'All 42 checks passed'; echo NOTE\"\"SENT\n")


def notification_check(_port: int) -> str:
    """vshell's notification banner: vnotify's banner slides in at the top right under the menu bar
    (its title and text are in the ink colour), and a click on it sends it away. A click on the
    clock opens the notification centre, which lists it; Escape closes the centre. With
    VOS_SMOKE_SHOTS set, the screen with the banner is kept there as banner.ppm."""
    ink = "1a1a1e"

    def tile(at):
        return sum(at(x, y) == ink for x in range(900, 1280, 1) for y in range(30, 140, 1))
    at = _screen_until(lambda at: tile(at) > 40)
    time.sleep(0.6)     # done sliding
    at = _screen_until(lambda at: tile(at) > 40)
    shown = tile(at)
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep and shown > 40:
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "banner.ppm"))
    qmp(_pointer(1098, 77))
    time.sleep(0.3)
    qmp(_button(True))
    time.sleep(0.1)
    qmp(_button(False))
    at = _screen_until(lambda at: tile(at) == 0)
    state = ("shown" if shown > 40 else f"none:{shown}") + ("," + ("gone" if tile(at) == 0 else "stayed"))
    # The notification centre, under the clock, still has it; Escape closes the centre
    qmp(_pointer(1200, 12))
    time.sleep(0.3)
    qmp(_button(True))
    time.sleep(0.1)
    qmp(_button(False))
    at = _screen_until(lambda at: tile(at) > 40)
    listed = tile(at) > 40
    if keep and listed:
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "centre.ppm"))
    _chord("esc")
    at = _screen_until(lambda at: tile(at) == 0)
    state += ",centre" if listed else ",nocentre"
    state += ",closed" if tile(at) == 0 else ",open"
    return f"echo BANNER={state}; vlaunchpad &\n"


def im_check(_port: int) -> str:
    """The input method protocol: imdemo's test window takes text through imdemo. Typed pinyin is
    composed (PREEDIT), Space and a digit commit candidates, and Enter with nothing composed goes
    past the input method to the window."""
    time.sleep(0.5)
    _type("nihao ")
    time.sleep(0.5)
    _type("shi2")
    time.sleep(0.5)
    _type("\n")
    time.sleep(1)
    # fcitx5 next, with English and the demo pinyin, for imdemo's window alone
    return ("kill %2; wait %2; mkdir -p /tmp/fh/.config/fcitx5; "
            "printf '[Groups/0]\\nName=T\\nDefault Layout=us\\nDefaultIM=demo-pinyin\\n"
            "[Groups/0/Items/0]\\nName=keyboard-us\\n[Groups/0/Items/1]\\nName=demo-pinyin\\n[Groups/0/Items/2]\\nName=hangul\\n[Groups/0/Items/3]\\nName=rime\\n"
            "[GroupOrder]\\n0=T\\n' > /tmp/fh/.config/fcitx5/profile; "
            "HOME=/tmp/fh UV_USE_IO_URING=0 fcitx5 > /tmp/f5.log 2>&1 & sleep 6; imdemo --probe 40 & sleep 3; echo F5\"\"READY\n")


def fcitx5_check(_port: int) -> str:
    """fcitx5 with the vOS frontend: Control+Space switches from English to the demo pinyin, whose
    candidates show in the candidate window; Space commits the first. Before the switch, letters
    reach the window as keys. Then Korean through fcitx5-hangul."""
    time.sleep(0.5)
    _type("a")
    time.sleep(0.5)
    _chord("ctrl", "spc")
    time.sleep(1)
    _type("shijie")
    time.sleep(1)
    keep = os.environ.get("VOS_SMOKE_SHOTS")
    if keep:
        _screen()
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "candidates.ppm"))
    _type(" ")
    time.sleep(1)
    # Control+Space again: Korean, where "gksrmf" on the Dubeolsik layout is 한글; Space ends the
    # syllable and goes on to the window
    _chord("ctrl", "spc")
    time.sleep(1)
    _type("gksrmf ")
    time.sleep(1)
    # And Rime: full pinyin, with the dictionaries built on the host; a whole sentence, where
    # Space takes the first candidate, 我正在尝试使用拼音进行输入. Its learning (the user
    # dictionary) is written when fcitx5 quits
    _chord("ctrl", "spc")
    time.sleep(3)
    _type("wozhengzaichangshishiyongpinyinjinxingshuru")
    time.sleep(4)
    if keep:
        _screen()
        shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, "rime.ppm"))
    _type(" ")
    time.sleep(2)
    return ("busybox grep -q 'vos: bound' /tmp/f5.log && echo F5BOUND=ok; kill %3 %2; sleep 2; kill %1; wait; "
            "busybox tail -5 /tmp/f5.log; ls -d /tmp/fh/.local/share/fcitx5/rime/luna_pinyin*.userdb && echo RIME_""USERDB=ok; "
            "echo F5\"\"END\n")


WS_HELLO = [  # A C client built in vOS against <vos_display.h> and libvosdisplay.a
    "#include <stdio.h>",
    "#include <vos_display.h>",
    "int main(void) {",
    "    vd_connection *c = vd_connect();",
    "    if (!c) return 1;",
    "    int w, h;",
    "    vd_screen_size(c, &w, &h);",
    "    vd_font *f = vd_font_builtin(2), *sans = vd_font_open(VD_FONT_SANS, 18);",
    "    if (!sans) return 2;",
    "    printf(\"VDHELLO=%dx%d text=%d sans=%d/%d%c\", w, h, vd_text_width(f, \"vOS\"),",
    "           vd_text_width(sans, \"vOS\"), vd_font_line_height(sans), 10);",
    "    vd_disconnect(c);",
    "    return 0;",
    "}",
]


GUI_COMMANDS = [
    # /etc/rc starts the desktop when there is a display; the framebuffer tests need it gone
    # It shows the login screen; log in as vos there, then stop it
    (PROMPT, "echo GREETER_UP=$(busybox pidof vgreeter | wc -w)\n"),
    ("GREETER_UP=1", greeter_login),
    (PROMPT, "fbtest info\n"),
    (PROMPT, "fbtest modes\n"),
    (PROMPT, "vtrace start -e display\n"),
    (PROMPT, "fbtest draw\n"),
    ("FB=", check_screen),
    (PROMPT, "fbtest cursor\n"),
    (PROMPT, "fbtest flushtimes\n"),
    (PROMPT, "fbtest flip\n"),
    (PROMPT, "fbtest input 20\n"),
    ("INPUT READY", inject_input),
    (PROMPT, "vtrace stop; vtrace dump -o /tmp/display.json 2>/dev/null; "
             "busybox grep -q fb_submit /tmp/display.json && busybox grep -q fb_done /tmp/display.json && "
             "busybox grep -q input /tmp/display.json && busybox printf 'DISPLAY_%s\\n' TRACED\n"),
    (PROMPT, "sdl_demo --frames 60\n"),
    ("SDL DONE", check_sdl_screen),
    (PROMPT, "sdl_demo --input 20\n"),
    ("SDL READY", inject_input),
    (PROMPT, "; ".join(f"echo '{line}' >> /tmp/h.c" for line in SDL_HELLO) +
             "; cc -I/usr/include/SDL2 /tmp/h.c -lSDL2 -lm -o /tmp/h && /tmp/h\n"),
    (PROMPT, "timeout 7 testsprite2 --info video; echo TS=$?\n"),
    (PROMPT, "mm_test memfd\n"),
    (PROMPT, "vdisplay & sleep 2; ls -l /run/vos-display\n"),
    (PROMPT, "wsdemo --seconds 30 &\n"),
    ("WS FOCUS true", "sleep 2; echo WSREADY\n"),
    ("WSREADY\r\n", ws_shot),
    ("WSSHOT", ws_click),
    ("WS KEY 30 false", "echo WSKEYS\n"),
    ("WSKEYS\r\n", ws_move),
    ("WSMOVED", ws_resize),
    ("WS CONFIGURE 420x250", ws_close),
    ("WS CLOSE", ws_gone),
    ("WSGONE", "wsdemo --dnd source --color cc5500 --size 300x220 --seconds 60 & sleep 1; "
               "wsdemo --dnd target --color 00aa55 --size 300x220 --seconds 60 & sleep 3; echo DND\"\"READY\n"),
    ("DNDREADY\r\n", dnd_check),
    ("DNDDONE\r\n", "vitra_obj /usr/share/vitra/models/knot.glb --seconds 1; vitra_showcase --seconds 1; vitra_tunnel --seconds 1; vitra_cube_vl --msaa --seconds 5 & sleep 2; echo CUBEREADY\n"),
    ("CUBEREADY\r\n", cube_check),
    ("WSC DONE", "; ".join(f"echo '{line}' >> /tmp/vd.c" for line in WS_HELLO) +
                 "; cc /tmp/vd.c -lvosdisplay -lharfbuzz -lfreetype -lm -o /tmp/vd && /tmp/vd\n"),
    (PROMPT, "vterm -e 'printf \"\\033[41m%40s\\033[0m\\n\" x; cat > /tmp/vtin' & sleep 3; echo VTREADY\n"),
    ("VTREADY\r\n", vt_check),
    ("VTIN=", "vterm -e htop & sleep 4; echo HTREADY\n"),
    ("HTREADY\r\n", htop_check),
    ("SBREADY\r\n", sb_check),
    ("SBDONE\r\n", "sdl_demo --window 400x300 --input 20 | tee /tmp/sd.out\n"),
    ("SDL READY", sdl_window_input),
    # The tablet's 0..32767 do not map back to whole pixels exactly: allow one pixel off
    ("SDL DONE", "busybox grep -qE 'SDL MOTION (99|100) (79|80)' /tmp/sd.out && echo SDLWIN=$((40+2)); "
                 "timeout 6 testsprite2 --geometry 320x240 --info video; vshell &\n"),
    ("vshell: ready", dock_check),
    ("WS MEMORY-LOW sent", memory_alert),
    ("NOTESENT", notification_check),
    ("vlaunchpad: ready", launchpad_check),
    ("TRASHPREP\r\n", trash_check),
    # dock_check stopped the window server: a fresh one for Visor's example
    (PROMPT, "vdisplay & sleep 2; visor_hello --test; echo VISOR=$((42+$?)); visor_kitdemo --test; visor_todo --test; vprefs --test; kill %1; wait\n"),
    ("visor_kitdemo: ready", kit_shot),
    ("visor_todo: ready", todo_shot),
    ("vprefs: ready", prefs_shot),
    (PROMPT, "vdisplay & sleep 2; imdemo --test 40 & sleep 4; echo IM\"\"READY\n"),
    ("IMREADY\r\n", im_check),
    ("F5READY\r\n", fcitx5_check),
    (PROMPT, "vdisplay & sleep 2; vview --seconds 30 & sleep 4; echo VV\"\"READY\n"),
    ("VVREADY\r\n", vview_menu),
    # Files over a folder of each kind of file, for its icons (kept as files.ppm for review)
    ("vview: actual size", "mkdir -p /tmp/fk/Documents /tmp/fk/Lens.app; cd /tmp/fk; "
                           "cp /usr/share/vos/icons/vterm.vicon /tmp/fk/; "
                           "for n in main.vl io.c blit.vsl build.sh notes.txt photo.png src.tar.gz disk.img; do echo x > $n; done; "
                           "cp /usr/bin/true run; cd /; vfiles /tmp/fk --view icon --seconds 20 & sleep 5; echo VF\"\"READY\n"),
    ("VFREADY\r\n", files_shot),
    (PROMPT, "exit\n"),
]
GUI_REQUIRED = ["DISPLAY_TRACED", "[INIT] VirtIO-GPU ready", "virtio-gpu: ", "[TEST] fbtest modes: PASS", "[TEST] fbtest draw: PASS", "SHOT=42",
                "[TEST] fbtest cursor: PASS", "[TEST] fbtest flushtimes: PASS", "[TEST] fbtest flip: PASS", "[TEST] fbtest input: PASS", "type 1 code 30 value 1",
                "type 3 code 0 value 16384", "QEMU Virtio Keyboard", "[TEST] mm_test: PASS (1/1)",
                "crw-rw----    1 root     video      29,   0", "44(video),105(input)",
                "SDL driver=vosfb window=1280x800 display=1280x800", "SDLSHOT=42", "SDL KEY A down",
                "SDL TEXT a", "SDL MOTION 640 200", "SDL input: ok", "HELLO=vosfb", "INFO: Video driver: vosfb", "frames per second", "TS=0",
                "vdisplay: listening on /run/vos-display, display 1280x800, 2 input devices", "srw-rw-rw-",
                "WS CONNECTED 1280x800", "WSSHOT content=336699", "label=text", "WS ENTER", "WS BUTTON 272 true",
                "WS KEY 30 true 97 0", "WSMOVED old=wallpaper new=336699", "WS CONFIGURE 420x250",
                "WSRESIZED inside=336699 outside=wallpaper", "WS CLOSE", "WSGONE=42",
                "WS DRAGSTART true", "WS DRAGENTER 2", "WS DROP text/plain;charset=utf-8 wsdemo-dnd 2", "WS DRAGENDED true 2",
                "ALTTAB=raised", "knot.glb: 4320 vertices, 8640 triangles", "vitra_showcase: ready", "vitra_tunnel: ready", "cube: ready", "CUBESHOT=orange", "VITRA WINDOW READY", "WSC CONNECTED 1280x800",
                "WSC DONE 100 frames", "VDHELLO=1280x800 text=48 sans=36/21",
                "VTSHOT=red", "VTIN=vterm-in", "HTOP=colour", "VTPASTE=history",
                "SDL driver=vosdisplay window=400x300 display=1280x800", "SDLWIN=42",
                "INFO: Video driver: vosdisplay", "GREETER=2vos", "SESSION_IM=4", "SESSION_IM_LEFT=0", "vshell: ready", "vclock: ready", "DOCK=minimized,restored", "MENU=opened,closed",
                "vshell: memory alert 2 sleep", "MEMALERT=closed,gone",
                "vshell: notification from Smoke: Build finished", "BANNER=shown,gone,centre,closed", "LAUNCHPAD=shown,closed", "DOCKADD=1vfiles,vmon,", "CTRLW=0", "LPFOLDER=1,", "TRASHDOCK=0", "TRASH=3,2,b,0", "vshell: empty trash asked", "vshell: emptied the Trash",
                "visor_hello: ready", "VISOR=42", "visor_kitdemo: vos, Wi-Fi off, volume 60%, saved 0", "KITSHOT=ok", "visor_todo: 2 items (milk, eggs), 1 done, draft ''", "TODOSHOT=ok", "vprefs: 14 panes, built true, 'scroll' finds 2, current password 'abc'", "PREFSSHOT=ok",
                "imdemo: bound", "IMTEST READY", "imdemo: activate imtest purpose 0", "imdemo: cursor", "IMTEST PREEDIT nihao",
                "imdemo: candidates", "IMTEST COMMIT U+4F60 U+597D", "IMTEST COMMIT U+65F6", "IMTEST KEY 28",
                "F5BOUND=ok", "IMTEST KEY 30", "IMTEST PREEDIT shijie", "IMTEST COMMIT U+4E16 U+754C",
                "IMTEST COMMIT U+D55C", "IMTEST COMMIT U+AE00",
                "IMTEST CARET END wo zheng zai chang shi shi yong pin yin jin xing shu ru", "IMTEST COMMIT " + " ".join("U+%04X" % ord(c) for c in "我正在尝试使用拼音进行输入"), "RIME_USERDB=ok", "F5END", "vview: Sample 480x320 (cap)", "vview: actual size",
                "WSEND"]
GUI_GROUPS = {"gui", "betterfly"}

# Conformance suite (Phase 22 step 1, Phase 29 item 7): all of musl libc-test, which every test has
# to pass (as an ordinary user, the way it is meant to run), and a quick Open POSIX subset
CONFORM_COMMANDS = [
    (PROMPT, "doas -u vos /bin/sh -c 'LIBC_TEST_TIMEOUT=30 /usr/vos/libc-test/run-libc-test.sh' > /tmp/lc.out; "
             "grep '^LIBC_TEST_SUMMARY:' /tmp/lc.out; "
             "grep -q '^LIBC_TEST_SUMMARY: .*(0 failed)' /tmp/lc.out && echo CONFORM_LC=O\"\"K\n"),
    (PROMPT, "OPTS_TIMEOUT=10 /usr/vos/posix-test/run-posix-test.sh mq_ > /tmp/op.out; "
             "grep '^OPTS_SUMMARY:' /tmp/op.out; "
             "(cd /usr/vos/posix-test/interfaces/mmap && ./21-1 >/dev/null) && "
             "awk '/^OPTS_SUMMARY:/{split($2,a,\"/\"); exit !(a[1] == a[2])}' /tmp/op.out && echo CONFORM_OPTS=O\"\"K\n"),
    (PROMPT, "/usr/vos/bin/dns_test\n"),
    (PROMPT, "exit\n"),
]
CONFORM_REQUIRED = ["LIBC_TEST_SUMMARY:", "CONFORM_LC=OK", "OPTS_SUMMARY:", "CONFORM_OPTS=OK", "[TEST] dns_test: PASS"]

# Dropbear SSH (Phase 22 step 3): host key generation, loopback ssh/scp, host-forwarded banner, and key persistence across reboot.
SSH_HOST_PORT = 0


def ssh_banner_check(_port: int) -> str:
    """Connect to QEMU's forwarded SSH port from the host and verify Dropbear's SSH-2.0 banner."""
    ok = False
    try:
        with socket.create_connection(("127.0.0.1", SSH_HOST_PORT), timeout=5) as s:
            s.settimeout(5)
            banner = s.recv(128).decode("ascii", errors="replace")
            ok = banner.startswith("SSH-2.0-dropbear")
    except OSError:
        ok = False
    return "echo SSH_FWD=" + ('o""k' if ok else "failed") + "\n"


SSH_COMMANDS = [
    (PROMPT, "ls -l /etc/dropbear/dropbear_ed25519_host_key && "
             "md5sum /etc/dropbear/dropbear_ed25519_host_key > /root/hk1 && echo SSH_KEY=o\"\"k\n"),
    (PROMPT, "DROPBEAR_PASSWORD=vos ssh -y root@127.0.0.1 'echo SSH_ROOT=ok:$(id -un)'\n"),
    (PROMPT, "DROPBEAR_PASSWORD=vos ssh -y vos@127.0.0.1 'echo SSH_VOS=ok:$(id -un)'\n"),
    (PROMPT, "DROPBEAR_PASSWORD=vos scp /etc/hostname root@127.0.0.1:/tmp/scp_host && "
             "cmp -s /etc/hostname /tmp/scp_host && echo SSH_SCP=o\"\"k\n"),
    (PROMPT, ssh_banner_check),
    ("SSH_FWD=", "exit\n"),
]
SSH_REQUIRED = ["SSH_KEY=ok", "SSH_ROOT=ok:root", "SSH_VOS=ok:vos", "SSH_SCP=ok", "SSH_FWD=ok"]

SSH_REBOOT_COMMANDS = [
    (PROMPT, "md5sum /etc/dropbear/dropbear_ed25519_host_key > /tmp/hk2 && "
             "cmp -s /root/hk1 /tmp/hk2 && echo SSH_PERSIST=o\"\"k\n"),
    (PROMPT, "exit\n"),
]
SSH_REBOOT_REQUIRED = ["SSH_PERSIST=ok"]

SOUND_COMMANDS = [
    (PROMPT, "test -c /dev/dsp && test -c /dev/mixer && echo DSP_DEV=ok\n"),
    (PROMPT, "/usr/vos/bin/sound_test\n"),
    (PROMPT, "/usr/vos/bin/vsound_test\n"),
    (PROMPT, "/usr/vos/bin/prefs_backend_test\n"),
    (PROMPT, "vsettings set volume 75 && vsettings get volume && vsettings set mute true && vsettings get mute && "
             "vsettings set mute false && vsettings set volume 100 && "
             "vplay /usr/share/vos/sounds/alert.wav && vplay /usr/share/vos/sounds/login.wav && echo SOUNDS_OK=1\n"),
    (PROMPT, "vplay --write-wav /tmp/tone.wav 440 200 && vplay /tmp/tone.wav && echo VPLAY_OK=1\n"),
    (PROMPT, "/usr/vos/bin/sdl_audio_test\n"),
    (PROMPT, "exit\n"),
]
SOUND_REQUIRED = ["[INIT] VirtIO-snd ready:", "DSP_DEV=ok", "[TEST] sound_test: PASS",
                  "[TEST] vsound_test: PASS",
                  "[TEST] prefs_backend_test: PASS",
                  "SOUNDS_OK=1", "VPLAY_OK=1", "[TEST] sdl_audio: PASS (driver=vosdsp)"]

# Kernel tracepoints (Phase 24, step 2): vtrace records a command and writes Chrome trace JSON.
# The markers are printed with printf, so the echoed command line does not match them.
TRACE_COMMANDS = [
    (PROMPT, "vtrace record -o /tmp/t.json -- busybox ls /usr/bin > /dev/null 2> /tmp/t.txt; busybox cat /tmp/t.txt\n"),
    (PROMPT, "busybox grep -q '\"cat\":\"syscall\"' /tmp/t.json && busybox grep -q '\"name\":\"getdents64\"' /tmp/t.json && "
             "busybox grep -q '\"cat\":\"running\"' /tmp/t.json && busybox grep -q 'busybox' /tmp/t.json && "
             "busybox tail -c 4 /tmp/t.json | busybox grep -q ']}' && busybox printf 'TRACE_%s\\n' JSON_OK\n"),
    (PROMPT, "vtrace record -e blk,syscall -o /tmp/b.json -- busybox dd if=/dev/urandom of=/root/trace.bin bs=4096 count=32 conv=fsync 2> /dev/null; "
             "busybox rm /root/trace.bin; busybox grep -q '\"cat\":\"blk\"' /tmp/b.json && busybox printf 'TRACE_%s\\n' BLK_OK\n"),
    (PROMPT, "su vos -c 'vtrace stat' 2>&1 | busybox grep -q 'run as root' && busybox printf 'TRACE_%s\\n' ROOT_ONLY\n"),
    (PROMPT, "busybox printf 'M width 1280\\nM height 800\\nM scale 2\\nM gpu 0\\nM period_us 16667\\n"
             "F 1 100000 3000 1000 500 1024 512 1\\nF 2 116000 4000 1000 500 2048 1024 1\\n"
             "I 1 99000 key 42\\nR 1 1\\nK 1 103500 104500 512\\n' > /tmp/disp.trace && "
             "vtrace report /tmp/disp.trace --json | busybox grep -q '\"frames\": 2' && "
             "busybox rm /tmp/disp.trace && busybox printf 'TRACE_%s\\n' REPORT_OK\n"),
    (PROMPT, "exit\n"),
]
TRACE_REQUIRED = ["vtrace: ", "system calls by time:", "getdents64", "threads by time on a hart:",
                  "TRACE_JSON_OK", "TRACE_BLK_OK", "TRACE_ROOT_ONLY", "TRACE_REPORT_OK"]

# The scheduler (Phase 24, step 4): nice weights share a hart in proportion (EEVDF), and a
# thread that sleeps 4 ms at a time among CPU hogs wakes on time; vtrace measures the wait.
# Per-thread QoS (Phase 27 decision 2): bands share a hart by their weights, nice stays inside
# a band, real-time throttling still leaves ordinary threads time.
SCHED_COMMANDS = [
    (PROMPT, "/usr/vos/bin/sched_test\n"),
    (PROMPT, "/usr/vos/bin/qos_test\n"),
    (PROMPT, "vtrace record -e switch,wake,name -o /tmp/s.json -- /usr/vos/bin/sched_test latency > /dev/null 2> /tmp/s.txt; "
             "busybox grep -A12 'threads by time' /tmp/s.txt\n"),
    (PROMPT, "exit\n"),
]
SCHED_REQUIRED = ["nice 0 vs nice 5 on one hart:", "epoll round trip:", "[TEST] sched_test: PASS", "wait avg",
                  "no crossing:", "rt cap:", "  pi: a PI futex owner", "  yield: worst", "  idle: nice 19 vs SCHED_IDLE", "  io: background", "[TEST] qos_test: PASS"]

# Kernel sanitizers (Phase 24, step 1): opt-in group run against build/kernel-san.{elf,img}.
SANITIZE_COMMANDS = [
    (PROMPT, "busybox cat /proc/vos/sanitizers\n"),
    (PROMPT, "su vos -c 'echo kfence_oob_write > /proc/vos/sanitizers' 2>&1 || busybox printf 'SAN_%s\\n' EPERM_OK\n"),
    (PROMPT, "echo kfence_oob_write > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kfence_oob_read > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kfence_uaf > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kfence_double_free > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kfence_canary > /proc/vos/sanitizers\n"),
    (PROMPT, "echo ubsan_overflow > /proc/vos/sanitizers\n"),
    (PROMPT, "echo ubsan_shift > /proc/vos/sanitizers\n"),
    (PROMPT, "echo ubsan_oob > /proc/vos/sanitizers\n"),
    (PROMPT, "/usr/vos/bin/kcov_test\n"),
    (PROMPT, "exit\n"),
]
SANITIZE_REQUIRED = [
    "[INIT] Sanitizers: kfence=on ubsan=on ssp=on kasan=off kcov=on (canary_random=1)",
    "kfence=on",
    "ubsan=on",
    "ssp=on",
    "kcov=on",
    "ssp_canary_random=1",
    "SAN_EPERM_OK",
    "[TEST] kfence_oob_write: PASS",
    "[TEST] kfence_oob_read: PASS",
    "[TEST] kfence_uaf: PASS",
    "[TEST] kfence_double_free: PASS",
    "[TEST] kfence_canary: PASS",
    "[TEST] ubsan_overflow: PASS",
    "[TEST] ubsan_shift: PASS",
    "[TEST] ubsan_oob: PASS",
    "[TEST] kcov_test: PASS",
]
SANITIZE_SSP_COMMANDS = [
    (PROMPT, "echo ssp_overflow > /proc/vos/sanitizers\n"),
]
SANITIZE_SSP_REQUIRED = [
    "[SSP] stack smashing detected",
    "stack-protector: kernel stack corrupted",
]

# KASAN (Phase 24, step 1b): opt-in group run against build/kernel-kasan.{elf,img}.
KASAN_COMMANDS = [
    (PROMPT, "busybox cat /proc/vos/sanitizers\n"),
    (PROMPT, "echo kasan_oob_write > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kasan_oob_read > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kasan_underflow > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kasan_uaf > /proc/vos/sanitizers\n"),
    (PROMPT, "echo kasan_memcpy_oob > /proc/vos/sanitizers\n"),
    (PROMPT, "busybox cat /proc/vos/sanitizers\n"),
    (PROMPT, "exit\n"),
]
KASAN_REQUIRED = [
    "[INIT] Sanitizers: kfence=off ubsan=on ssp=on kasan=on kcov=off (canary_random=1)",
    "kasan=on",
    "[TEST] kasan_oob_write: PASS",
    "[TEST] kasan_oob_read: PASS",
    "[TEST] kasan_underflow: PASS",
    "[TEST] kasan_uaf: PASS",
    "[TEST] kasan_memcpy_oob: PASS",
    "kasan_quarantine=",
]

VITRA_GPU_COMMANDS = [
    "/usr/vos/bin/gpu3d_test",
    "/usr/vos/bin/vitra_gpu_test",
    "/usr/bin/vitra_tunnel --seconds 1",
    "exit",
]
VITRA_GPU_REQUIRED = [
    "[INIT] VirtIO-GPU 3D",
    "[TEST] gpu3d_test: PASS",
    "[TEST] vitra_gpu clear: PASS",
    "[TEST] vitra_gpu phong: PASS",
    "[TEST] vitra_gpu blend: PASS",
    "[TEST] vitra_gpu stencil: PASS",
    "[TEST] vitra_gpu msaa: PASS",
    "[TEST] vitra_gpu tunnel: PASS",
    "[TEST] vitra_gpu_test: PASS",
]

# The GPU compositor (Phase 25 U7): the desktop on a VirtIO-GPU 3D device shows what the CPU
# compositor shows, the right way up
GPU_SHOTS = {}


def _shot_pixels() -> tuple:
    shot = os.path.join(os.path.dirname(QMP_PATH), "gpu.ppm")
    reply = qmp({"execute": "screendump", "arguments": {"filename": shot}})[0]
    if "error" not in reply:
        return read_ppm(shot)
    # A GL display has no surface for screendump: take the QEMU window from the X server instead
    GPU_SHOTS["error"] = reply["error"].get("desc", "?").replace(" ", "_")
    try:
        tree = subprocess.run(["xwininfo", "-root", "-tree"], capture_output=True, text=True, timeout=10).stdout
        ids = [line.split()[0] for line in tree.splitlines() if "QEMU" in line and line.strip().startswith("0x")]
        best = (0, 0, b"")
        for wid in ids:  # The largest of the windows that can be taken
            r = subprocess.run(["import", "-window", wid, "-depth", "8", f"ppm:{shot}"], timeout=20,
                               capture_output=True, text=True)
            if r.returncode != 0:
                GPU_SHOTS["error"] = (r.stderr.strip().split("\n")[0][:60] or "import").replace(" ", "_")
                continue
            got = read_ppm(shot)
            if got[0] * got[1] > best[0] * best[1]:
                best = got
        if best[2]:
            GPU_SHOTS["error"] = ""
        return best
    except (OSError, subprocess.SubprocessError) as e:
        GPU_SHOTS["error"] = type(e).__name__
        return 0, 0, b""


def _keep_shot(name: str) -> None:
    """With VOS_SHOT_DIR set, the last picture is kept there under name."""
    shot = os.path.join(os.path.dirname(QMP_PATH), "gpu.ppm")
    if os.environ.get("VOS_SHOT_DIR") and os.path.exists(shot):
        shutil.copyfile(shot, os.path.join(os.environ["VOS_SHOT_DIR"], name))


def gpu_login(_port: int) -> str:
    time.sleep(2)
    _type("vos\n")
    time.sleep(10)          # The session, its Dock and menu bar, and the GPU's first frames
    # Over the Dock and away: its icons grow and shrink back, which the GPU draws in the top
    # layer alone and only where it changed; the picture compared below must come out whole
    for x in range(420, 860, 20):
        qmp(_pointer(x, 775))
        time.sleep(0.03)
    qmp(_pointer(640, 300))
    time.sleep(3)
    return "busybox ps -o user,comm | busybox grep -q 'vos *vshell' && echo GPUSESSION=up; echo GPUSHOT1\n"


def gpu_shot_gpu(_port: int) -> str:
    GPU_SHOTS["gpu"] = _shot_pixels()
    _keep_shot("gpu-compositor.ppm")
    return "vsettings set --system compositor cpu; sleep 4; echo GPUSHOT2\n"


def gpu_shot_cpu(_port: int) -> str:
    """Compares the GPU's picture with the CPU's, as it is and upside down."""
    w, h, gpu = GPU_SHOTS.get("gpu", (0, 0, b""))
    w2, h2, cpu = _shot_pixels()
    _keep_shot("cpu-compositor.ppm")
    if not gpu or (w, h) != (w2, h2) or not cpu:
        return f"echo GPUCMP=noshot:{w}x{h}:{w2}x{h2}:{GPU_SHOTS.get('error', '')}\n"
    def diff(flip):
        total = n = 0
        for y in range(0, h, 7):
            gy = h - 1 - y if flip else y
            for x in range(0, w, 7):
                i, j = (y * w + x) * 3, (gy * w + x) * 3
                total += abs(gpu[j] - cpu[i]) + abs(gpu[j + 1] - cpu[i + 1]) + abs(gpu[j + 2] - cpu[i + 2])
                n += 3
        return total / max(n, 1)
    up, down = diff(False), diff(True)
    verdict = "match" if up < down and up < 12 else ("flipped" if down < up else "different")
    print(f"gpu-desktop: GPU against CPU picture: {verdict}, mean difference {up:.1f} (upside down {down:.1f})",
          file=sys.stderr)
    lit = sum(1 for k in range(0, len(gpu), 3 * 97) if gpu[k] + gpu[k + 1] + gpu[k + 2] > 30)
    return f"echo GPUCMP={verdict} up={up:.1f} down={down:.1f} lit={lit}; vsettings set --system compositor auto\n"


GPU_DESKTOP_COMMANDS = [
    (PROMPT, "echo GREETER_UP=$(busybox pidof vgreeter | wc -w)\n"),
    ("GREETER_UP=1", gpu_login),
    ("GPUSHOT1\r\n", gpu_shot_gpu),
    ("GPUSHOT2\r\n", gpu_shot_cpu),
    # Started on the GPU, and never fell back to the CPU
    (PROMPT, "busybox grep -q 'GPU compositor, 1280x800' /tmp/vdisplay.log && "
             "! busybox grep -q 'compositor failed' /tmp/vdisplay.log && echo GPUCOMP=$((40+2)); "
             "busybox grep -i 'gpu' /tmp/vdisplay.log; exit\n"),
]
GPU_DESKTOP_REQUIRED = ["[INIT] VirtIO-GPU 3D", "GPUSESSION=up", "GPUCMP=match", "GPUCOMP=42"]

# Betterfly against a Betterfly2 server on the host (its Docker deployment, gateway :54342), only
# with an image built with BF2_PROTO_DIR: bf2_client signs up the account below, logs in and
# fetches its own user info
BF2_ACCOUNT = os.environ.get("VOS_BF2_ACCOUNT", "vostest1")
BF2_PASSWORD = os.environ.get("VOS_BF2_PASSWORD", "vostest-pass-1")
BF2_URL = "wss://10.0.2.2:54342/ws /etc/betterfly/dev-ca.pem localhost"


def betterfly_shot(name: str, check=None, then: str = ""):
    """Betterfly (a private app, built with BETTERFLY_DIR) in its --test pictures: the picture named
    after "BFSHOT name", kept as betterfly-<name>.ppm with VOS_SMOKE_SHOTS set; `check(at)` must
    hold for it (the chat shows one's own bubble in Betterfly's colour)."""
    def shot(_port: int) -> str:
        at = _screen_until(check) if check else _screen()
        keep = os.environ.get("VOS_SMOKE_SHOTS")
        if keep:
            shutil.copy(os.path.join(os.path.dirname(QMP_PATH), "ws.ppm"), os.path.join(keep, f"betterfly-{name}.ppm"))
        ok = "ok" if check is None or check(at) else "missing"
        return f"echo BFSHOT_{name.upper()}={ok}\n{then}"
    return shot


def _bf_own_bubble(at) -> bool:
    return sum(at(x, y) == "c5e8e2" for x in range(300, 1280, 4) for y in range(40, 780, 4)) > 20


# Against a Betterfly2 server on the host (docker compose in a Betterfly2 checkout), with an image
# built with BF2_PROTO_DIR, BETTERFLY_DIR and BF2_CA: the protocol check, two accounts talking,
# then the app on the desktop sending a message
BETTERFLY_COMMANDS = [
    (PROMPT, "echo GREETER_UP=$(busybox pidof vgreeter | wc -w)\n"),
    ("GREETER_UP=1", greeter_login),
    (PROMPT, f"bf2_client {BF2_URL} {BF2_ACCOUNT} {BF2_PASSWORD}\n"),
    (PROMPT, f"HOME=/tmp/bft betterfly_session_test {BF2_URL}\n"),
    (PROMPT, f"HOME=/tmp/bfc betterfly_channel_test {BF2_URL}\n"),
    (PROMPT, "vdisplay & sleep 2; vshell & sleep 4; HOME=/tmp/bfh /Applications/Betterfly.app/bin/betterfly --test vostest1 vostest-pass-1 vostest2 &\n"),
    ("BFSHOT chat", betterfly_shot("chat", _bf_own_bubble)),
    ("BFSHOT contacts", betterfly_shot("contacts")),
    ("BFSHOT group", betterfly_shot("group")),
    ("BFSHOT dark", betterfly_shot("dark")),
    ("BFSHOT sheet", betterfly_shot("sheet")),
    ("BFSHOT settings", betterfly_shot("settings")),
    ("BFSHOT login", betterfly_shot("login")),
    ("BFSHOT signup", betterfly_shot("signup", then="kill %3 %2 %1; wait; echo BFEND\n")),
    ("BFEND", "exit\n"),
]
BETTERFLY_REQUIRED = ["[TEST] bf2_client: PASS", "[TEST] betterfly session: PASS", "[TEST] betterfly channels: PASS",
                      "[TEST] betterfly app: PASS",
                      "BFSHOT_CHAT=ok", "BFSHOT_LOGIN=ok"]

# Memory for the groups that need more than the default (VOS_MEM still wins)
# The groups that use memory up keep 512M: with more they take longer for nothing
# kernel: regress_test's reclaim_mapped fills memory to 85% and expects mapped file pages to be
# reclaimed, which 1 GiB holds without.
GROUP_MEM = {"rustc": "2G", "mm": "512M", "refault": "512M", "kernel": "512M"}
OPT_GROUPS = {
    "rustc": [(RUSTC_COMMANDS, RUSTC_REQUIRED)],
    "betterfly": [(BETTERFLY_COMMANDS, BETTERFLY_REQUIRED)],
    "refault": [(in_vsh(["swap_test refault", "exit"]), ["[TEST] refault: PASS"])],
    "sanitize": [(SANITIZE_COMMANDS, SANITIZE_REQUIRED), (SANITIZE_SSP_COMMANDS, SANITIZE_SSP_REQUIRED)],
    "kasan": [(KASAN_COMMANDS, KASAN_REQUIRED)],
    "vitra-gpu": [(in_vsh(VITRA_GPU_COMMANDS), VITRA_GPU_REQUIRED)],
    "gpu-desktop": [(GPU_DESKTOP_COMMANDS, GPU_DESKTOP_REQUIRED)],
}
PANIC_BOOTS = {("sanitize", 2)}

PREFS_COMMANDS = [
    (PROMPT, "rm -f /tmp/prefs-session.sock; "
             "/usr/sbin/vsession --no-display --no-spawn --socket /tmp/prefs-session.sock "
             "--desktop-conf /etc/vos/desktop.conf > /tmp/prefs-sess.log 2>&1 & SPID=$!\n"),
    (PROMPT, "for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do "
             "test -S /tmp/prefs-session.sock && break; sleep 1; done; "
             "HOME=/tmp/prefs_smoke_home /usr/vos/bin/prefs_smoke_test --session-sock /tmp/prefs-session.sock; "
             "RC=$?; kill $SPID 2>/dev/null || true; wait $SPID 2>/dev/null || true; "
             "rm -f /tmp/prefs-session.sock /tmp/prefs-sess.log; echo PREFS_RC=$RC\n"),
    # Claude's seven panes save their settings their own way and read them back (vprefs --check)
    (PROMPT, "mkdir -p /tmp/vprefs-check/.config/vos; HOME=/tmp/vprefs-check vprefs --check; echo VPREFS_CHECK=$?\n"),
    (PROMPT, "exit\n"),
]
PREFS_REQUIRED = ["[TEST] prefs_smoke_test: PASS", "PREFS_RC=0", "vprefs: check ok 8 panes", "VPREFS_CHECK=0"]

# ===== Python 3.13 & base libraries (Phase 32) =====
_PORT_LOCAL = threading.local()
PY_HTTP_HOST_PORT = 0


def py_http_hostfwd_check(_unused: int) -> str:
    """Fetch a file served by `python3 -m http.server 8000` inside the guest via QEMU hostfwd."""
    port = getattr(_PORT_LOCAL, "py_http_port", PY_HTTP_HOST_PORT)
    ok = False
    last_err = ""
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    for _ in range(80):
        try:
            with opener.open(f"http://127.0.0.1:{port}/vos-hostfwd.txt", timeout=2) as r:
                body = r.read().decode("utf-8", errors="replace").strip()
                if r.status == 200 and body == "vos-hostfwd-ok":
                    ok = True
                    break
                last_err = f"status={r.status} body={body!r}"
        except Exception as e:
            last_err = repr(e)
            time.sleep(0.2)
    if ok:
        return "echo PY_HOSTFWD=OK\n"
    return f"echo PY_HOSTFWD=ERR:{last_err!r}; cat /tmp/pyhf.log 2>/dev/null || true\n"


PYTHON_COMMANDS = [
    (PROMPT, "python3 --version; "
             "python3 -c \""
             "import sys, zlib, bz2, lzma, sqlite3, ctypes, ssl, hashlib, json, "
             "xml.etree.ElementTree as ET, datetime, urllib.request, threading, "
             "http.server, functools, tempfile, os, _ssl, _sqlite3, _ctypes; "
             "assert _ssl.__file__.endswith('.so'), _ssl.__file__; "
             "assert _sqlite3.__file__.endswith('.so'), _sqlite3.__file__; "
             "assert _ctypes.__file__.endswith('.so'), _ctypes.__file__; "
             "assert zlib.decompress(zlib.compress(b'vos-zlib')) == b'vos-zlib'; "
             "assert bz2.decompress(bz2.compress(b'vos-bz2')) == b'vos-bz2'; "
             "assert lzma.decompress(lzma.compress(b'vos-xz')) == b'vos-xz'; "
             "db = sqlite3.connect(':memory:'); "
             "db.execute('create table t(x int, y text)'); "
             "db.execute('insert into t values(7, ?)', ('ok',)); "
             "assert db.execute('select x,y from t').fetchall() == [(7, 'ok')]; "
             "assert ET.fromstring('<r a=\\\"1\\\">hi</r>').text == 'hi'; "
             "assert len(hashlib.sha256(b'abc').hexdigest()) == 64; "
             "libc = ctypes.CDLL(None); libc.strlen.restype = ctypes.c_size_t; "
             "assert libc.strlen(b'hello') == 5; "
             "assert datetime.datetime.now(datetime.timezone.utc).year >= 2026; "
             "ctx = ssl.create_default_context(); "
             "assert ctx.cert_store_stats()['x509_ca'] >= 100, ctx.cert_store_stats(); "
             "import socket; "
             "assert socket.getservbyname('https', 'tcp') == 443; "
             "assert socket.getprotobyname('tcp') == 6; "
             "fd = os.open('/tmp/py_sys.bin', os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o600); "
             "os.posix_fallocate(fd, 0, 64); "
             "assert os.fstat(fd).st_size == 64; "
             "os.posix_fadvise(fd, 0, 64, os.POSIX_FADV_NORMAL); "
             "assert os.pwritev(fd, [b'ab', b'cd'], 10) == 4; "
             "b1, b2 = bytearray(2), bytearray(2); "
             "assert os.preadv(fd, [b1, b2], 10) == 4 and (bytes(b1), bytes(b2)) == (b'ab', b'cd'); "
             "os.close(fd); os.unlink('/tmp/py_sys.bin'); "
             "print('PY_MODS=OK')\"\n"),
    (PROMPT, "python3 -c \""
             "import functools, http.server, os, tempfile, threading, urllib.request; "
             "d = tempfile.mkdtemp(prefix='pyhttp_'); "
             "open(os.path.join(d, 'hi.txt'), 'wb').write(b'hello-vos-http'); "
             "handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=d); "
             "srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler); "
             "port = srv.server_address[1]; "
             "th = threading.Thread(target=srv.serve_forever, daemon=True); th.start(); "
             "body = urllib.request.urlopen(f'http://127.0.0.1:{port}/hi.txt', timeout=10).read(); "
             "srv.shutdown(); srv.server_close(); "
             "assert body == b'hello-vos-http', body; "
             "print('PY_HTTP=OK')\"\n"),
    (PROMPT, "python3 -c \""
             "import base64, hashlib, os, subprocess, tempfile, zipfile; "
             "td = tempfile.mkdtemp(prefix='pypip_'); "
             "whl = os.path.join(td, 'vosdemo-1.0.0-py3-none-any.whl'); "
             "files = {"
             "'vosdemo/__init__.py': b'VAL = 1234\\n', "
             "'vosdemo-1.0.0.dist-info/METADATA': b'Metadata-Version: 2.1\\nName: vosdemo\\nVersion: 1.0.0\\n', "
             "'vosdemo-1.0.0.dist-info/WHEEL': b'Wheel-Version: 1.0\\nGenerator: vos\\nRoot-Is-Purelib: true\\nTag: py3-none-any\\n'}; "
             "rec = []; "
             "z = zipfile.ZipFile(whl, 'w'); "
             "[ (z.writestr(k, v), rec.append(f'{k},sha256={base64.urlsafe_b64encode(hashlib.sha256(v).digest()).rstrip(b\\\"=\\\").decode()},{len(v)}')) for k, v in files.items() ]; "
             "rec.append('vosdemo-1.0.0.dist-info/RECORD,,'); "
             "z.writestr('vosdemo-1.0.0.dist-info/RECORD', '\\n'.join(rec) + '\\n'); "
             "z.close(); "
             "r = subprocess.run(['pip3', 'install', '--no-index', '--no-build-isolation', '--no-deps', '--break-system-packages', whl], check=True); "
             "print('PY_PIP_INSTALL=OK')\" && "
             "python3 -c \"import vosdemo; assert vosdemo.VAL == 1234; print('PY_PIP_IMPORT=OK')\"\n"),
    (PROMPT, "python3 -c \""
             "import argparse, json, re, socket, tempfile; "
             "p = argparse.ArgumentParser(); p.add_argument('--n', type=int); "
             "a = p.parse_args(['--n', '9']); "
             "assert json.loads(json.dumps({'n': a.n}))['n'] == 9; "
             "assert re.sub(r'\\x1b\\[[0-9;]*m', '', '\\x1b[32mok\\x1b[0m') == 'ok'; "
             "print('PY_HARNESS=OK')\"\n"),
    (PROMPT, "mkdir -p /tmp/pyhf && echo vos-hostfwd-ok > /tmp/pyhf/vos-hostfwd.txt && "
             "python3 -m http.server 8000 --bind 0.0.0.0 --directory /tmp/pyhf >/tmp/pyhf.log 2>&1 & "
             "echo $! > /tmp/pyhf.pid; sleep 1\n"),
    (PROMPT, py_http_hostfwd_check),
    (PROMPT, "kill $(cat /tmp/pyhf.pid) 2>/dev/null || true; wait 2>/dev/null || true; rm -rf /tmp/pyhf /tmp/pyhf.pid /tmp/pyhf.log\n"),
    # vLang's tls and http modules against a Python HTTPS server with a test CA (Phase 35)
    (PROMPT, "T=/usr/share/vos/test-tls; python3 $T/serve.py 8443 $T/cert.pem $T/key.pem >/tmp/tls-serve.log 2>&1 & "
             "TPID=$!; https_test 8443 $T/ca.pem; echo HTTPS_RC=$?; ws_test 8443 $T/ca.pem; echo WS_RC=$?; "
             "kill $TPID 2>/dev/null || true; wait 2>/dev/null || true\n"),
    (PROMPT, "exit\n"),
]
PYTHON_REQUIRED = ["Python 3.13.", "PY_MODS=OK", "PY_HTTP=OK", "PY_PIP_INSTALL=OK", "PY_PIP_IMPORT=OK", "PY_HARNESS=OK", "PY_HOSTFWD=OK",
                   "[TEST] https_test: PASS", "HTTPS_RC=0", "[TEST] ws_test: PASS", "WS_RC=0"]

GROUPS = {
    "core": [(in_vsh(CORE_COMMANDS), CORE_REQUIRED), (in_vsh(PERSIST_COMMANDS), PERSIST_REQUIRED)],
    "posix": [(in_vsh(POSIX_COMMANDS), POSIX_REQUIRED)],
    "fs": [(in_vsh(FS_COMMANDS), FS_REQUIRED), FS_REBOOT],
    "journal": [],
    "mm": [(in_vsh(MM_COMMANDS), MM_REQUIRED)],
    "pty": [(in_vsh(PTY_COMMANDS), PTY_REQUIRED)],
    "timers": [(in_vsh(TIMER_COMMANDS), TIMER_REQUIRED)],
    "unix": [(in_vsh(UNIX_COMMANDS), UNIX_REQUIRED)],
    "rust": [(in_vsh(RUST_COMMANDS), RUST_REQUIRED)],
    "kernel": [(in_vsh(KERNEL_COMMANDS), KERNEL_REQUIRED)],
    "vitra": [(in_vsh(VITRA_COMMANDS), VITRA_REQUIRED)],
    "bash": [(BASH_COMMANDS, BASH_REQUIRED)],
    "jobs": [(JOBS_COMMANDS, JOBS_REQUIRED)],
    "fish": [(FISH_COMMANDS, FISH_REQUIRED)],
    "tools": [(TOOLS_COMMANDS, TOOLS_REQUIRED)],
    "clang": [(CLANG_COMMANDS, CLANG_REQUIRED)],
    "toolchain": [(in_vsh(TOOLCHAIN_COMMANDS), TOOLCHAIN_REQUIRED)],
    "extras": [(EXTRAS_COMMANDS, EXTRAS_REQUIRED)],
    "conform": [(CONFORM_COMMANDS, CONFORM_REQUIRED)],
    "ssh": [(SSH_COMMANDS, SSH_REQUIRED), (SSH_REBOOT_COMMANDS, SSH_REBOOT_REQUIRED)],
    "users": [(USERS_COMMANDS, USERS_REQUIRED)],
    "gui": [(GUI_COMMANDS, GUI_REQUIRED)],
    "sound": [(SOUND_COMMANDS, SOUND_REQUIRED)],
    "trace": [(TRACE_COMMANDS, TRACE_REQUIRED)],
    "sched": [(SCHED_COMMANDS, SCHED_REQUIRED)],
    "prefs": [(PREFS_COMMANDS, PREFS_REQUIRED)],
    "python": [(PYTHON_COMMANDS, PYTHON_REQUIRED)],
}

FORBIDDEN_MARKERS = ["PANIC:", "FAIL"]
BOOT_TIMEOUT = 60.0
IDLE_TIMEOUT = 20.0  # Longest silent stretch in a healthy run is a few seconds


def qemu_machine(record: bool = False) -> list:
    """The QEMU program and machine for ARCH; the kernel goes in with -kernel either way."""
    if ARCH == "aarch64":
        # Native speed under the Hypervisor framework on Apple Silicon, else emulation.
        # Record/replay needs TCG.
        native = os.uname().sysname == "Darwin" and os.uname().machine == "arm64"
        accel = "tcg" if record else os.environ.get("VOS_ACCEL", "hvf" if native else "tcg")
        cpu = "host" if accel in ("hvf", "kvm") else "cortex-a76"
        cpu = os.environ.get("VOS_CPU", cpu)   # VOS_CPU=max (with VOS_ACCEL=tcg): SVE
        return ["qemu-system-aarch64", "-machine", "virt,gic-version=3", "-accel", accel, "-cpu", cpu]
    return ["qemu-system-riscv64", "-machine", "virt", "-cpu", "rv64,v=true", "-bios", "default"]


# fish 4 asks the terminal for its Primary Device Attributes (CSI c) each time it starts and waits
# up to 10 s for the answer. vterm answers as a VT220; on the serial console the harness does.
DA1_QUERY = "\x1b[0c"
DA1_REPLY = b"\x1b[?62;22c"


def answer_queries(proc, output: str, answered: int) -> int:
    """Answers the DA1 queries in `output` after offset `answered`; returns the new offset."""
    while proc.stdin and (at := output.find(DA1_QUERY, answered)) >= 0:
        answered = at + len(DA1_QUERY)
        proc.stdin.write(DA1_REPLY)
        proc.stdin.flush()
    return answered


def run_boot(kernel_elf: str, disk_img: str, commands: list, timeouts: tuple = (BOOT_TIMEOUT, IDLE_TIMEOUT),
             gui: bool = False, gpu_3d: bool = False, sound_wav: str = "", record: str = "",
             mem: str = "") -> str:
    """Boots once and drives the console (with `mem` of memory unless VOS_MEM is set). With `record` (a path prefix), QEMU records the run
    (record/replay): PREFIX.rr is the event log, PREFIX.img the disk as it was at power-on,
    PREFIX.kernel the kernel, PREFIX.json the command line, and PREFIX.log the console;
    tests/replay.py PREFIX runs it again exactly."""
    global QMP_PATH, SSH_HOST_PORT, PY_HTTP_HOST_PORT
    commands = BOOT_PREFIX + list(commands) + BOOT_SUFFIX
    extra = []
    if gui:
        QMP_PATH = os.path.join(os.path.dirname(disk_img), "qmp.sock")
        extra = GUI_DEVICES + ["-qmp", f"unix:{QMP_PATH},server=on,wait=off"]
    if gpu_3d:
        if gui:  # The desktop on the 3D device, with input and QMP
            extra = [d.replace("virtio-gpu-device", "virtio-gpu-gl-device") for d in extra]
        else:
            extra += ["-device", "virtio-gpu-gl-device"]
        extra += ["-display", "sdl,gl=on", "-serial", "stdio", "-monitor", "none"]
    if sound_wav:
        extra += ["-audiodev", f"wav,id=snd0,path={sound_wav}",
                  "-device", "virtio-sound-device,audiodev=snd0"]
    with socket.socket() as probe:  # Free host ports for telnet and SSH into the guest
        probe.bind(("127.0.0.1", 0))
        telnet_port = probe.getsockname()[1]
    with socket.socket() as probe2:
        probe2.bind(("127.0.0.1", 0))
        ssh_port = probe2.getsockname()[1]
    with socket.socket() as probe3:
        probe3.bind(("127.0.0.1", 0))
        py_http_port = probe3.getsockname()[1]
    SSH_HOST_PORT = ssh_port
    PY_HTTP_HOST_PORT = py_http_port
    _PORT_LOCAL.py_http_port = py_http_port
    drive = ["-drive", f"file={disk_img},format=raw,if=none,id=hd0"]
    if record:
        # The disk goes through blkreplay and the network through filter-replay, so both replay
        # from the log; the disk as it is at power-on is kept for the replay to start from.
        copy_image(disk_img, record + ".img")
        shutil.copyfile(kernel_elf, record + ".kernel")  # A rebuild must not change the replay
        kernel_elf = record + ".kernel"
        drive = ["-drive", f"file={disk_img},format=raw,if=none,id=hd0-direct",
                 "-drive", "driver=blkreplay,if=none,image=hd0-direct,id=hd0"]
        # -seed fixes what QEMU itself randomizes, such as the device tree's rng-seed, which the
        # event log does not hold: without it the guest's randomness differs in the replay
        extra += ["-object", "filter-replay,id=replay0,netdev=net0",
                  "-icount", f"shift=auto,rr=record,rrfile={record}.rr", "-seed", "1"]
    argv = qemu_machine(bool(record)) + [
        "-smp", os.environ.get("VOS_SMP", "2"),  # Harts and memory can be varied per run
        "-m", os.environ.get("VOS_MEM") or mem or "1G",
        *([] if gpu_3d else ["-nographic"]),
        "--no-reboot",
    ] + drive + [
        "-device", "virtio-blk-device,drive=hd0",
        # 10.0.2.100:7 echoes what a connection sends: QEMU runs cat for each one.
        "-netdev", f"user,id=net0,guestfwd=tcp:10.0.2.100:7-cmd:cat,hostfwd=tcp:127.0.0.1:{telnet_port}-:23,hostfwd=tcp:127.0.0.1:{ssh_port}-:22,hostfwd=tcp:127.0.0.1:{py_http_port}-:8000",
        "-device", "virtio-net-device,netdev=net0",
        "-device", "virtio-rng-device",  # For vrngd, a user-space driver
        "-kernel", os.path.abspath(kernel_elf),
    ] + extra
    if record:
        with open(record + ".json", "w") as f:
            json.dump({"argv": argv, "disk": disk_img, "arch": ARCH}, f, indent=1)
    env = None
    if gpu_3d and gui:  # On X11, so the window can be captured (see _shot_pixels)
        env = dict(os.environ, SDL_VIDEODRIVER="x11", DISPLAY=os.environ.get("DISPLAY", ":0"))
    proc = subprocess.Popen(
        argv,
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    output = ""
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")  # Characters may span reads
    steps = [c if isinstance(c, tuple) else ("", c + "\n") for c in commands]
    seen = 0  # Output before this offset has been matched already
    answered = 0  # and the terminal queries before this one answered
    boot_timeout, idle_timeout = timeouts
    deadline = time.monotonic() + boot_timeout
    last_output = time.monotonic()
    fd = proc.stdout.fileno()
    try:
        while time.monotonic() < min(deadline, last_output + idle_timeout):
            ready, _, _ = select.select([fd], [], [], 0.1)
            if not ready:
                continue
            data = os.read(fd, 65536)
            if not data:
                break  # Powered off
            last_output = time.monotonic()
            output += decoder.decode(data)
            answered = answer_queries(proc, output, answered)
            while steps and (at := output.find(steps[0][0], seen)) >= 0:
                marker, text = steps.pop(0)
                seen = at + len(marker)
                if callable(text):  # Work on the host, e.g. a telnet connection, that yields the next input
                    text = text(telnet_port)
                proc.stdin.write(text.encode())
                proc.stdin.flush()
            if "\n" in output.partition("[TEST] kernel: PASS")[2] or "\n" in output.partition("PANIC:")[2]:
                break
        else:
            output += "\n<timed out>\n"
        if len(steps) > len(BOOT_SUFFIX):
            output += f"\n<ended while waiting for {steps[0][0]!r}>\nFAIL"
    finally:
        if record:
            # QEMU completes the event log's header when it exits: let it shut down cleanly
            proc.terminate()
            try:
                proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                pass
        proc.kill()
        proc.wait()
    if record:
        with open(record + ".log", "w") as f:
            f.write(output)
    return output


def copy_image(src: str, dst: str) -> None:
    # Clone on APFS, which is instant and uses no space until the guest writes.
    if sys.platform != "darwin" or subprocess.run(["cp", "-c", src, dst], stderr=subprocess.DEVNULL).returncode:
        shutil.copyfile(src, dst)


def check_wav_output(path: str) -> str:
    if not os.path.exists(path):
        return f"missing WAV output {path}"
    data = open(path, "rb").read()
    if len(data) < 44 + 16000 or data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        return f"bad WAV output (len={len(data)})"
    pcm = data[44:]
    peak = 0
    for i in range(0, len(pcm) - 1, 2):
        sample = int.from_bytes(pcm[i:i + 2], "little", signed=True)
        if abs(sample) > peak:
            peak = abs(sample)
    if peak <= 1000:
        return f"WAV output appears silent (len={len(data)}, peak={peak})"
    return ""


def run_boot_and_kill(kernel_elf: str, disk_img: str, commands: list, marker: str,
                      kill_delay: float, timeout: float = BOOT_TIMEOUT) -> str:
    """Boot QEMU, run commands, wait for `marker`, sleep `kill_delay`, then SIGKILL QEMU."""
    commands = BOOT_PREFIX + list(commands)
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        telnet_port = probe.getsockname()[1]
    with socket.socket() as probe2:
        probe2.bind(("127.0.0.1", 0))
        ssh_port = probe2.getsockname()[1]
    with socket.socket() as probe3:  # The guest's python3 -m http.server, as in run_qemu
        probe3.bind(("127.0.0.1", 0))
        py_http_port = probe3.getsockname()[1]
    argv = qemu_machine(False) + [
        "-smp", os.environ.get("VOS_SMP", "2"),
        "-m", os.environ.get("VOS_MEM", "1G"),
        "-nographic",
        "--no-reboot",
        "-drive", f"file={disk_img},format=raw,if=none,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-netdev", f"user,id=net0,guestfwd=tcp:10.0.2.100:7-cmd:cat,hostfwd=tcp:127.0.0.1:{telnet_port}-:23,hostfwd=tcp:127.0.0.1:{ssh_port}-:22,hostfwd=tcp:127.0.0.1:{py_http_port}-:8000",
        "-device", "virtio-net-device,netdev=net0",
        "-device", "virtio-rng-device",  # For vrngd, a user-space driver
        "-kernel", os.path.abspath(kernel_elf),
    ]
    proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    output = ""
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    steps = [c if isinstance(c, tuple) else ("", c + "\n") for c in commands]
    seen = 0
    answered = 0
    deadline = time.monotonic() + timeout
    fd = proc.stdout.fileno()
    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([fd], [], [], 0.05)
            if ready:
                chunk = os.read(fd, 4096)
                if not chunk:
                    break
                output += decoder.decode(chunk)
                answered = answer_queries(proc, output, answered)
            if steps and (not steps[0][0] or steps[0][0] in output[seen:]):
                prompt, text = steps.pop(0)
                if prompt:
                    seen = output.index(prompt, seen) + len(prompt)
                if proc.stdin:
                    proc.stdin.write(text.encode())
                    proc.stdin.flush()
            if not steps and marker in output[seen:]:
                time.sleep(kill_delay)
                proc.kill()
                break
        else:
            proc.kill()
    finally:
        proc.wait()
        if proc.stdin:
            proc.stdin.close()
        if proc.stdout:
            proc.stdout.close()
    return output


def run_journal_crash_group(kernel_elf: str, disk_img: str) -> tuple[bool, str]:
    start = time.monotonic()
    replayed_any = False
    delays = [0.15, 0.45, 0.85]
    with tempfile.TemporaryDirectory(prefix="vos_journal_") as tmp:
        disk = os.path.join(tmp, "disk.img")
        copy_image(disk_img, disk)
        for i, delay in enumerate(delays, 1):
            crash_out = run_boot_and_kill(
                kernel_elf, disk, in_vsh(["journal_test churn"]), "JCHURN 2", delay
            )
            if "JCHURN 2" not in crash_out:
                return False, f"{crash_out}\njournal (cycle {i} churn) FAILED: did not reach JCHURN 2"
            problems = fsckvfs.check(disk, replay_journal=True)
            if problems:
                return False, f"journal (cycle {i} pre-recovery fsck --replay) FAILED:\n" + "\n".join(problems[:20])
            verify_out = run_boot(
                kernel_elf, disk, in_vsh(["journal_test verify", "exit"]),
                (BOOT_TIMEOUT, IDLE_TIMEOUT)
            )
            bad = [m for m in FORBIDDEN_MARKERS if m in verify_out]
            missing = [m for m in BOOT_REQUIRED + ["[TEST] journal_verify: PASS"] if m not in verify_out]
            if bad or missing:
                return False, (f"{verify_out}\njournal (cycle {i} verify) FAILED: "
                               f"forbidden={bad} missing={missing}")
            if "[DISK] journal replay:" in verify_out:
                replayed_any = True
            problems = fsckvfs.check(disk)
            if problems:
                return False, f"journal (cycle {i} post-recovery fsck) FAILED:\n" + "\n".join(problems[:20])
    if not replayed_any:
        return False, "journal FAILED: mount-time journal replay did not trigger across 3 crash cycles"
    return True, f"journal: PASS ({time.monotonic() - start:.1f}s)"


def run_group(name: str, kernel_elf: str, disk_img: str) -> tuple[bool, str]:
    if name == "journal":
        return run_journal_crash_group(kernel_elf, disk_img)
    start = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="vos_smoke_") as tmp:
        disk = os.path.join(tmp, "disk.img")
        copy_image(disk_img, disk)
        wav_path = os.path.join(tmp, "out.wav") if name == "sound" else ""
        record_dir = os.environ.get("VOS_RECORD", "")
        if record_dir:
            os.makedirs(record_dir, exist_ok=True)
        boots = OPT_GROUPS[name] if name in OPT_GROUPS else GROUPS[name]
        for boot, (commands, required) in enumerate(boots, 1):
            expect_panic = (name, boot) in PANIC_BOOTS
            record = os.path.join(os.path.abspath(record_dir), f"{name}-boot{boot}") if record_dir else ""
            timeouts = SLOW_GROUPS.get(name, (BOOT_TIMEOUT, IDLE_TIMEOUT))
            if expect_panic:
                timeouts = (BOOT_TIMEOUT, 5.0)
            if record:  # Recording runs under icount, a dozen times slower (fish starts slowly)
                timeouts = (timeouts[0] * 12, timeouts[1] * 12)
            output = run_boot(kernel_elf, disk, commands, timeouts,
                              gui=name in GUI_GROUPS or name == "gpu-desktop",
                              gpu_3d=name in ("vitra-gpu", "gpu-desktop"),
                              sound_wav=wav_path, record=record, mem=GROUP_MEM.get(name, ""))
            bad = [] if expect_panic else [m for m in FORBIDDEN_MARKERS if m in output]
            base_req = [] if expect_panic else BOOT_REQUIRED
            missing = [m for m in base_req + required if m not in output]
            if name == "jobs":  # Ends by powering off instead of leaving the shell
                missing = [m for m in missing if m != "[TEST] kernel: PASS"]
            if bad or missing:
                return False, (f"{output}\n{name} (boot {boot}) FAILED: "
                               f"forbidden={bad} missing={missing}")
        if wav_path:
            wav_err = check_wav_output(wav_path)
            if wav_err:
                return False, f"{name} FAILED: {wav_err}"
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
    # The groups that drive QEMU over QMP share QMP_PATH (and the X display), so they take turns
    qmp_lock = threading.Lock()

    def run_one(n: str):
        if n in GUI_GROUPS or n == "gpu-desktop":
            with qmp_lock:
                return run_group(n, kernel_elf, disk_img)
        return run_group(n, kernel_elf, disk_img)

    with ThreadPoolExecutor(workers) as pool:
        for passed, report in pool.map(run_one, names):
            print(report)
            ok = ok and passed
    print("SMOKE TEST PASSED (INCLUDING REBOOT PERSISTENCE)" if ok else "SMOKE TEST FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
