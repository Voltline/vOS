# vOS

Operating system kernel targeting the 64-bit RISC-V (`RV64`, `Sv39`) architecture with static `musl` libc, LLVM cross-compilation support, native **L25** userland execution, and an interactive shell (`/bin/sh`).

## Build and Run

Requires LLVM (`clang`, `llvm-ar`, `ld.lld`), `qemu-system-riscv64`, and sibling `../L25-Compiler` (for L25 userland apps):

```bash
make         # Build sysroot (musl, compiler-rt builtins, libl25rt), userland, and build/kernel.elf
make test    # Run headless QEMU smoke test (PMM, Sv39, VFS, musl, L25, and /bin/sh)
make run     # Boot vOS interactively into /bin/sh (Ctrl-A X to exit QEMU)
```

## Documentation

- [Architecture Assessment and Long-Term System Roadmap](docs/architecture-and-roadmap.md)
