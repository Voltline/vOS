# vOS

Operating system kernel for 64-bit RISC-V (`RV64`, `Sv39`) and AArch64 (QEMU `virt`, GICv3, 39-bit VA; native speed under HVF on Apple Silicon) with **SMP up to 8 harts** and RAM sized from the device tree (up to 4 GiB), full POSIX process/terminal semantics (`fork`, `execve`, `#!` shebang, `clone`/`futex` threads, job control/process groups, POSIX signals and timers, `timerfd`/`eventfd`/`signalfd`/`epoll`, `termios` terminals with pseudo-terminals (`/dev/ptmx`, `/dev/pts`) and per-session controlling terminals, `fcntl`, `ppoll`/`pselect6`), **VirtIO-net** + Ethernet/ARP/IPv4/ICMP/UDP stack with TCP retransmission and NewReno congestion control, DHCP, & POSIX sockets plus Unix domain sockets with descriptor passing, persistent **vFS v3** storage (links, permissions, timestamps, FIFOs, file locks, device nodes), `mount`/`umount` of tmpfs, procfs, and devtmpfs, `chroot`, `inotify`, `splice`/`copy_file_range`, System V shared memory, message queues, and semaphores, POSIX message queues, CPU affinity and `SCHED_FIFO`/`SCHED_RR` scheduling, full `getrusage` over a 512 MiB VirtIO-blk disk, `musl` libc + LLVM C++20 runtime (`libc++`/`libc++abi`/`libunwind`), both static and shared, with dynamic linking (`ld-musl`, `dlopen`, `ldd`) and ASLR, + `ncurses`, full **GNU Bash 5.2.37** (`/bin/sh`, with `readline`/history/job control), **fish 4.9.3** (the login shell, with job control, universal variables, and completions), **Rust 1.100.1** (`rustc` and `cargo` that build Rust programs on vOS itself), **multiple users** (`login`, `/etc/shadow` with SHA-512 hashes, `su`, `passwd`, `adduser`, and SSH logins), a **BusyBox** userland (~160 utilities) with `/proc`, **Vim 9.1** with vLang syntax highlighting, **clang/clang++ 19** that compile and link C and C++ on vOS itself, GNU make, tmux, htop, **strace 6.12**, and **gdb 15.2** (on a full `ptrace`, with software single-step), first-party **vLang** (`.vl` / `vlangc`) commands such as `ls`, `cat`, `head`, and `tail`, and **one-command native self-hosting** (`vlangc src.vl -o out` via `/bin/llc` + `/bin/ld.lld`). On top of that a **graphical desktop**, written in vLang: VirtIO-GPU and evdev drivers with `/dev/fb0`, the **`vdisplay`** window server (its own protocol over a Unix socket, shared-memory buffers, G2-continuous corners, shadows, frosted glass, HiDPI at scale 2, damage-rectangle flushes, a real-time compositor), a macOS-like menu bar and Dock with menus (**`vshell`**), a login and lock screen with fast user switching over per-user sessions (**`vgreeter`** + **`vsession`**), wallpapers and settings in `desktop.conf`, Source Sans 3, HarmonyOS Sans SC and Noto Sans Mono through FreeType, two SDL2 backends (full screen and windowed) so ported SDL programs run, **VirtIO sound** (`/dev/dsp`, `vplay`), **RVV and NEON** with lazy vector context switching, and the applications **`vterm`** (a full xterm-compatible terminal with scrollback, selection, and mouse reporting, running fish, Vim, htop, and tmux), **`vfiles`**, **`vedit`**, **`vprefs`**, **`vview`**, and **`vclock`**. Rendering in 3D is **Vitra**, vOS's own tiled software rasterizer (`libvitra.a`, `vitra.h`, and a vLang module that takes shaders as vLang function values), with the `vitra_cube` and `vitra_obj` examples.

## Build and Run

Requires LLVM (`clang`, `llvm-ar`, `ld.lld`), `cmake`, `ninja`, `python3`, `rustup` (Homebrew's is fine: it need not be on `PATH`), `qemu-system-riscv64` (and `qemu-system-aarch64` for AArch64), and sibling `../vLang` (for `.vl` / `vlangc` userland apps). `make doctor` checks them and prints one line for each that is missing, then whether GitHub, static.rust-lang.org, and crates.io answer.

The first build downloads third-party sources (each checked against its SHA-256) and Rust crates. Where a host is slow or unreachable, name a mirror once in `vos.conf` (copy `vos.conf.example`, which lists the settings: `GNU_MIRROR`, `VOS_MIRRORS` for any other host, `VOS_CRATES_MIRROR` for crates.io, `RUSTUP_DIST_SERVER` for Rust itself); a download that fails says which setting would help.

```bash
make doctor  # What is missing on this machine, and which download hosts answer
```

```bash
make         # Build sysroot (musl, compiler-rt builtins, libvlangrt), kernel.elf, and disk.img
make test    # Run parallel QEMU smoke tests (PMM, Sv39, VirtIO-blk vFS persistence, POSIX semantics, Bash and BusyBox, job control, native vLang toolchain)
make run     # Boot with persistent build/disk.img and log in on the console (`exit` logs out, `poweroff` turns it off; Ctrl-A X kills QEMU)
make run-gui # The same with a display window, a keyboard, and a tablet. The desktop starts at boot: log in at the greeter, then try the Dock, `vterm`, and `vitra_obj`
```

The image carries rustc and cargo for vOS itself ([docs/rust.md](docs/rust.md)); building them takes an hour or two the first time, and `make RUST_NATIVE=0` leaves them out.

`ARCH=aarch64` builds and runs the AArch64 port instead, under `build/aarch64/` (`make ARCH=aarch64`, `make ARCH=aarch64 test`, `make ARCH=aarch64 run`); on an Apple Silicon Mac it runs under HVF at native speed. Both architectures have the same userland.

Log in as `root` or `vos`; both passwords start as `vos` (change them with `passwd`). While `make run` is running, `ssh -p 2222 root@localhost` on the host opens another session; telnet is only for logins inside vOS (`telnet 127.0.0.1`), since it sends passwords in the clear. `make run SMP=4 MEM=2G` boots with more harts and memory (up to 8 and 4 GiB).

For faster native C++ builds on vOS, precompiled libc++ headers (covering `<iostream>`, `<vector>`, `<string>`, `<algorithm>`, `<map>`, `<unordered_map>`, `<memory>`, `<fstream>`, `<sstream>`, etc.) are installed under `/usr/include/c++/v1/`:

```bash
clang++ -include-pch /usr/include/c++/v1/vos_std.hpp.pch app.cpp -o app
clang++ -O2 -include-pch /usr/include/c++/v1/vos_std.O2.hpp.pch app.cpp -o app
```

To use a different language standard (e.g. `-std=c++20`), rebuild a matching PCH on vOS once with `clang++ -std=c++20 -x c++-header /usr/include/c++/v1/vos_std.hpp -o /tmp/std20.pch`.

## Documentation

- [Quickstart & Hands-On Guide](docs/quickstart.md)
- [Architecture Assessment and Long-Term System Roadmap](docs/architecture-and-roadmap.md)
- [The vOS Display Protocol](docs/display-protocol.md)
- [Vitra: The Plan for vOS's Renderer](docs/vitra-plan.md)
- [Vitra API & Architecture Guide](docs/vitra.md)
- [Vitra Shader Language (`.vsl`) Specification](docs/vsl.md)
