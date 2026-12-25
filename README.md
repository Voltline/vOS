# vOS

Operating system kernel for 64-bit RISC-V (`RV64`, `Sv39`) and AArch64 (QEMU `virt`, GICv3, 39-bit VA; native speed under HVF on Apple Silicon) with **SMP up to 8 harts** and RAM sized from the device tree (up to 4 GiB), full POSIX process/terminal semantics (`fork`, `execve`, `#!` shebang, `clone`/`futex` threads, job control/process groups, POSIX signals and timers, `timerfd`/`eventfd`/`signalfd`/`epoll`, `termios` terminals with pseudo-terminals (`/dev/ptmx`, `/dev/pts`) and per-session controlling terminals, `fcntl`, `ppoll`/`pselect6`), **VirtIO-net** + Ethernet/ARP/IPv4/ICMP/UDP stack with TCP retransmission and NewReno congestion control, DHCP, & POSIX sockets plus Unix domain sockets with descriptor passing, persistent **vFS v3** storage (links, permissions, timestamps, FIFOs, file locks, device nodes), `mount`/`umount` of tmpfs, procfs, and devtmpfs, `chroot`, `inotify`, `splice`/`copy_file_range`, System V shared memory, message queues, and semaphores, POSIX message queues, CPU affinity and `SCHED_FIFO`/`SCHED_RR` scheduling, full `getrusage` over a 512 MiB VirtIO-blk disk, `musl` libc + LLVM C++20 runtime (`libc++`/`libc++abi`/`libunwind`), both static and shared, with dynamic linking (`ld-musl`, `dlopen`, `ldd`) and ASLR, + `ncurses`, full **GNU Bash 5.2.37** (`/bin/sh`, with `readline`/history/job control), **fish 3.7.1** (the login shell, with job control, universal variables, and completions), **multiple users** (`login`, `/etc/shadow` with SHA-512 hashes, `su`, `passwd`, `adduser`, and telnet logins), a **BusyBox** userland (~160 utilities) with `/proc`, **Vim 9.1** with vLang syntax highlighting, **clang/clang++ 19** that compile and link C and C++ on vOS itself, GNU make, tmux, htop, **strace 6.12**, and **gdb 15.2** (on a full `ptrace`, with software single-step), first-party **vLang** (`.vl` / `vlangc`) commands such as `ls`, `cat`, `head`, and `tail`, and **one-command native self-hosting** (`vlangc src.vl -o out` via `/bin/llc` + `/bin/ld.lld`).

## Build and Run

Requires LLVM (`clang`, `llvm-ar`, `ld.lld`), `qemu-system-riscv64` (and `qemu-system-aarch64` for AArch64), and sibling `../vLang` (for `.vl` / `vlangc` userland apps):

```bash
make         # Build sysroot (musl, compiler-rt builtins, libvlangrt), kernel.elf, and disk.img
make test    # Run parallel QEMU smoke tests (PMM, Sv39, VirtIO-blk vFS persistence, POSIX semantics, Bash and BusyBox, job control, native vLang toolchain)
make run     # Boot with persistent build/disk.img and log in on the console (`exit` logs out, `poweroff` turns it off; Ctrl-A X kills QEMU)
make run-gui # The same with a display window, a keyboard, and a tablet: /dev/fb0 and /dev/input/event* (try `fbtest draw`, `sdl_demo`, `testsprite2`, or the window server: `vdisplay & wsdemo`)
```

`ARCH=aarch64` builds and runs the AArch64 port instead, under `build/aarch64/` (`make ARCH=aarch64`, `make ARCH=aarch64 test`, `make ARCH=aarch64 run`); on an Apple Silicon Mac it runs under HVF at native speed. Both architectures have the same userland.

Log in as `root` or `vos`; both passwords start as `vos` (change them with `passwd`). While `make run` is running, `ssh -p 2222 root@localhost` or `telnet localhost 2323` on the host opens another session. `make run SMP=4 MEM=2G` boots with more harts and memory (up to 8 and 4 GiB).

For faster native C++ builds on vOS, precompiled libc++ headers (covering `<iostream>`, `<vector>`, `<string>`, `<algorithm>`, `<map>`, `<unordered_map>`, `<memory>`, `<fstream>`, `<sstream>`, etc.) are installed under `/usr/include/c++/v1/`:

```bash
clang++ -include-pch /usr/include/c++/v1/vos_std.hpp.pch app.cpp -o app
clang++ -O2 -include-pch /usr/include/c++/v1/vos_std.O2.hpp.pch app.cpp -o app
```

To use a different language standard (e.g. `-std=c++20`), rebuild a matching PCH on vOS once with `clang++ -std=c++20 -x c++-header /usr/include/c++/v1/vos_std.hpp -o /tmp/std20.pch`.

## Documentation

- [Architecture Assessment and Long-Term System Roadmap](docs/architecture-and-roadmap.md)
- [The vOS Display Protocol](docs/display-protocol.md)
- [Work Split: Claude and Gemini](docs/work-split.md)
