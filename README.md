# vOS

Operating system kernel targeting the 64-bit RISC-V (`RV64`) architecture.

## Build and Run

Requires LLVM (`clang` + `ld.lld`) and `qemu-system-riscv64`:

```bash
make         # Compile and link build/kernel.elf
make test    # Run headless QEMU boot and kernel self-test suite
make run     # Boot vOS interactively in QEMU (OpenSBI + virt)
```

## Documentation

- [Architecture Assessment and Long-Term System Roadmap](docs/architecture-and-roadmap.md)
