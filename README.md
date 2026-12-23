# vOS

Operating system kernel targeting the 64-bit RISC-V (`RV64`, `Sv39`) architecture with **2-hart SMP**, preemptive POSIX threads (`clone`/`futex`) & signals (`rt_sigaction`/`rt_sigreturn`), **VirtIO-net** + lightweight Ethernet/ARP/IPv4/ICMP/UDP/TCP stack & POSIX sockets, persistent **vFS v2** storage over VirtIO-blk, 256 MiB physical RAM, POSIX IPC (`pipe2`, `dup`/`dup3`, `envp`), static `musl` libc + LLVM C++20 runtime (`libc++`/`libc++abi`/`libunwind`), first-party **vLang** (`.vl` / `vlangc`, `import os;`, `import net;`, `spawn`) coreutils, interactive shell (`/bin/sh`), and **one-command native self-hosting** (`vlangc src.vl -o out` via `/bin/llc` + `/bin/ld.lld`).

## Build and Run

Requires LLVM (`clang`, `llvm-ar`, `ld.lld`), `qemu-system-riscv64`, and sibling `../vLang` (for `.vl` / `vlangc` userland apps):

```bash
make         # Build sysroot (musl, compiler-rt builtins, libl25rt), kernel.elf, and disk.img
make test    # Run two-boot QEMU smoke test (PMM, Sv39, VirtIO-blk vFS persistence, pipes/envp, musl, vLang, /bin/sh)
make run     # Boot vOS interactively into /bin/sh with persistent build/disk.img (Ctrl-A X to exit)
```

## Documentation

- [Architecture Assessment and Long-Term System Roadmap](docs/architecture-and-roadmap.md)
