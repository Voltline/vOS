# vOS

Operating system kernel targeting the 64-bit RISC-V (`RV64`, `Sv39`) architecture with **2-hart SMP**, full POSIX process/terminal semantics (`fork`, `execve`, `#!` shebang, `clone`/`futex` threads, job control/process groups, POSIX signals and timers, `timerfd`/`eventfd`/`signalfd`, `termios` terminals with pseudo-terminals (`/dev/ptmx`, `/dev/pts`) and per-session controlling terminals, `fcntl`, `ppoll`/`pselect6`), **VirtIO-net** + lightweight Ethernet/ARP/IPv4/ICMP/UDP/TCP stack & POSIX sockets plus Unix domain sockets with descriptor passing, persistent **vFS v3** storage (links, permissions, timestamps, FIFOs, file locks) over a 512 MiB VirtIO-blk disk, 256 MiB physical RAM, static `musl` libc + LLVM C++20 runtime (`libc++`/`libc++abi`/`libunwind`) + `ncurses`, full **GNU Bash 5.2.37** (`/bin/sh`, with `readline`/history/job control), **fish 3.7.1** (the login shell, with job control, universal variables, and completions), a **BusyBox** userland (~160 utilities) with `/proc`, **Vim 9.1** with vLang syntax highlighting, **clang/clang++ 19** that compile and link C and C++ on vOS itself, GNU make, tmux, and htop, first-party **vLang** (`.vl` / `vlangc`) commands such as `ls`, `cat`, `head`, and `tail`, and **one-command native self-hosting** (`vlangc src.vl -o out` via `/bin/llc` + `/bin/ld.lld`).

## Build and Run

Requires LLVM (`clang`, `llvm-ar`, `ld.lld`), `qemu-system-riscv64`, and sibling `../vLang` (for `.vl` / `vlangc` userland apps):

```bash
make         # Build sysroot (musl, compiler-rt builtins, libvlangrt), kernel.elf, and disk.img
make test    # Run parallel QEMU smoke tests (PMM, Sv39, VirtIO-blk vFS persistence, POSIX semantics, Bash and BusyBox, job control, native vLang toolchain)
make run     # Boot into a fish login shell with persistent build/disk.img (`exit` powers off; Ctrl-A X kills QEMU)
```

## Documentation

- [Architecture Assessment and Long-Term System Roadmap](docs/architecture-and-roadmap.md)
