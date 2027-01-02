# vOS Technical Report: Current Architecture Assessment and Long-Term System Roadmap

**Document Version:** 2.0  
**Date:** 2026-12-26  
**Target Architectures:** RISC-V 64-bit (`RV64`, `Sv39`) and AArch64 (`ARMv8-A`, 4 KiB 4-level paging)  
**Scope:** Current System Baseline, Architecture Decision Records (ADRs), `musl` / LLVM / vLang Platform, and Phase 1–25 Roadmap

---

## 1. Executive Summary

`vOS` is a dual-architecture monolithic operating system kernel targeting **RISC-V 64-bit (`RV64`)** and **AArch64 (`ARMv8-A`)** under QEMU. Starting from a minimal RV64 supervisor trap skeleton, it has evolved through Phases 1–25 into a self-hosting POSIX desktop operating system featuring SMP, `musl` + `libc++` + native `clang`/`lld`/`vlangc`, a journaled `vFS v4` filesystem with dentry and page caches, full VirtIO peripherals (async blk, net/TCP/UDP/DNS/SSH, sound, input, GPU 2D/3D Virgl), the **Vitra** 3D renderer and `.vsl` shader compiler, and the **`vdisplay`** Liquid Glass desktop with first-party **vLang** applications (`vshell`, `vterm`, `vfiles`, `vedit`, `vprefs`, `vclock`, `vview`, `vmon`, `vlens`).

The historical ADRs and phase sections below are preserved for reference alongside current status updates.

---

## 2. Current System Baseline (2026-12-26)

### 2.1 Build and Execution Environment

- **Build Orchestration:** `Makefile` (wrapped by `toolchain/vmake` for locked parallel builds) supports `ARCH=riscv64` (default) and `ARCH=aarch64`, plus `GPU_3D=1` for VirtIO-GPU 3D (Virgl) on WSLg/GL-capable QEMU hosts and sanitizer kernel variants (`kernel-san`, `kernel-kasan`).
- **Compiler & Linker:** LLVM `clang` (`-std=c11 -O2 -ffreestanding -nostdlib`) and `ld.lld`, portable across macOS (Homebrew LLVM) and Linux (distribution LLVM 18).
- **Runtime Platform:** QEMU `virt` on both RV64 (OpenSBI, Sv39, RVV) and AArch64 (HVF on Apple Silicon, 4 KiB 4-level paging, NEON/ASIMD).

### 2.2 Implemented Subsystems

| Subsystem | Key Paths | Current Capabilities |
| :--- | :--- | :--- |
| **Core Kernel & SMP** | `kernel/core/`, `kernel/proc/`, `kernel/arch/` | Dual-arch RV64 & AArch64 boot, SMP scheduling (2+ harts), signals, ptrace, futexes (normal/robust/PI), `io_uring`, Capsicum capability FDs, reduced `proc_lock` contention (tick & signal fast paths). |
| **Memory & Virtualization** | `kernel/mm/` | Sv39 & ARMv8-A demand paging, CoW `fork`, `mmap`/`munmap`/`mprotect`/`mremap`, 2 MiB huge pages (direct map + transparent/chardev), generation-based hardware ASIDs, reverse-mapped page-cache reclaim. |
| **Filesystem & Block** | `kernel/fs/`, `kernel/drivers/blk.c` | `vFS v4` ordered metadata journal, 4-level lock hierarchy (no global `fs_mutex`), 1024-entry LRU dentry cache, write-back block cache, async interrupt-driven `virtio-blk` with scatter-gather merging and read-ahead, `tmpfs`, `devfs`, `procfs` (incl. `/proc/vos/*`). |
| **Networking & Services** | `kernel/net/`, `user/apps/` | VirtIO-net, ARP/IPv4/ICMP/UDP/TCP (IPv4 fragmentation and reassembly, so UDP datagrams up to 65507 bytes, dynamic backlog, waiting loopback connect, `SO_RCVBUF`-bounded UDP queue), DHCP DNS → `/etc/resolv.conf`, Dropbear SSH/SCP server & client, OpenDoas. |
| **Observability & Sanitizers** | `kernel/core/trace.c`, `kernel/mm/` | Lock-free per-hart tracepoints (`/dev/trace`, `vtrace` Chrome JSON), QEMU record/replay (`tests/replay.py`), `kernel-san` (KFENCE + UBSAN + stack canary + `kcov`), `kernel-kasan` (1:8 shadow + quarantine). |
| **Graphics, Audio & 3D** | `kernel/drivers/virtio_gpu*.c`, `user/vitra/` | VirtIO-GPU 2D (`VOSFB_FLUSH` damage rects) and 3D Virgl (`/dev/vosgpu`), VirtIO-sound (`/dev/dsp`, `vplay`, SDL2 `vosdsp`), Vitra software + Virgl backends, 4× MSAA, `.vsl` shader compiler (`vslc` C11 + TGSI), OBJ/glTF 2.0 viewer. |
| **Desktop & First-Party Apps** | `user/display/`, `user/apps/` | `vdisplay` window server (HiDPI `1x`/`2x` live reload, G2 cubic superellipse corners, 4-tier crystal-clear Liquid Glass with bilinear bevel refraction, `WINDOW_SET_ANCHOR`, `ROLE_LENS`), `vshell` (menu bar, macOS-proportioned resizable Dock), `vterm`, `vfiles`, `vedit`, `vprefs`, `vclock`, `vview`, `vmon`, `vlens`, `vgreeter`/`vsession`, `anim.vl`. |
| **Toolchains & Conformance** | `toolchain/`, `user/apps/` | Static `musl`, `libunwind`/`libc++abi`/`libc++`, native `-O2`/ThinLTO/mimalloc `clang`/`lld`/`llc` with PCH, self-hosting `vlangc`, Rust targets (`riscv64-vos-linux-musl`, `aarch64-vos-linux-musl`) through `toolchain/vos-cargo`, `fish` 4, `bash`, `vim`, `htop`, `tmux`, `strace`, `gdb`, vLang coreutils replacements, musl 1.2.6 with vOS's patches, all 485 musl `libc-test` tests passing, and the Open POSIX Test Suite (LTP 20260930) with no unexpected results. |

### 2.3 Ongoing Work

- **Phase 25 (Milestone B & C, led by Claude):** remaining context menus (`vterm`, `vview`, Dock, desktop), close/minimize/zoom compositor animations, true Dock icon bitmap magnification & reorder, system Drag & Drop protocol (with Capsicum FD handoff), and optional Vitra Virgl-backed compositor with Dual-Kawase `.vsl` shaders for **Visor**.

---

## 3. Strategic Architectural Decisions

### 3.1 ISA Word Size: RV32 vs. RV64 Evaluation

A critical architectural decision must be made early, as it directly affects paging, ABI layout, `musl` integration, and LLVM support:

- **RV32 (Sv32, 32-bit virtual address space):**
  - *Advantages:* Lower complexity for initial page table bring-up; `musl` (v1.2+) officially supports `riscv32` (using 64-bit `time_t`); LLVM supports `riscv32` code generation cleanly.
  - *Constraints:* A 4 GiB total virtual address space (typically 2–3 GiB available to user space) severely constrains memory-intensive workloads. While cross-compiled vLang programs will run comfortably on RV32, **natively hosting LLVM (compilation, optimization passes, and `lld` linking) inside a 32-bit address space is impractical** due to memory exhaustion and limited upstream testing of 32-bit LLVM hosts.
- **RV64 (Sv39, 64-bit virtual address space):**
  - *Advantages:* Ample virtual address space (512 GiB under Sv39) for memory-mapped files, dynamic allocators, and native compiler toolchains; first-class upstream testing across QEMU, OpenSBI, `musl`, `compiler-rt`, `libc++`, and LLVM.
- **Decision (Adopted):** `vOS` targets **RV64 (Sv39)** exclusively from Phase 0 onward. The kernel compiles with `-march=rv64imac -mabi=lp64 -mcmodel=medany` to keep kernel-mode execution free of floating-point register state while providing a clean 64-bit foundation for `musl`, LLVM, and vLang.

### 3.2 C Standard Library Strategy: Adopting `musl`

`musl` is well-suited for `vOS` due to its compact architecture, permissive MIT license, clean static-linking model, and well-defined RISC-V port. However, `musl` assumes a Linux-compatible RISC-V system call ABI (`ecall` with syscall number in `a7`, arguments in `a0`–`a5`, negative `errno` return in `a0`).

To avoid premature complexity, `musl` integration should proceed in three stages:

1. **Stage A (Bootstrap Runtime):** Implement a minimal internal user-space runtime (`libvos`) with thin `ecall` wrappers to validate `U-mode` transitions, ELF loading, and basic I/O.
2. **Stage B (Linux-Aligned Syscall ABI & Static `musl` Subset):** Align `vOS` system call numbers, structures (`struct stat`, `struct timespec`, `struct iovec`), and `errno` conventions with Linux's generic RISC-V (`asm-generic/unistd.h`) ABI. This allows `musl` to be compiled for `vOS` with minimal or zero patching of `musl` internals.
3. **Stage C (Full Static `musl` Userland):** Support thread-local storage (`tp` register initialization), `brk`/`mmap` heap backing, standard streams (`stdio`), signals (minimal subset), and POSIX file descriptors, producing standard `libc.a`, `crt1.o`, `crti.o`, and `crtn.o` artifacts in a dedicated `vOS` sysroot.

### 3.3 LLVM and vLang First-Party Language Architecture

Supporting LLVM and making vLang the first-party language of `vOS` encompasses two distinct engineering tiers that must be decoupled in planning:

#### Tier 1: `vOS` as a First-Class LLVM Compilation Target (Cross-Compilation)

In this tier, the vLang compiler and LLVM toolchain run on the host machine (macOS/Linux) and emit native `vOS` ELF executables:

```
  [vLang Source]
       |
       v
  [vLang Compiler Frontend] ---> Emits LLVM IR (targeting riscv{32,64}-unknown-vos)
       |
       v
  [LLVM Optimizer & RISC-V Backend] ---> Generates RISC-V ELF Object Files (.o)
       |
       v
  [LLD Linker] + [vOS Sysroot: crt*.o, musl libc.a, libclang_rt.builtins.a, libvlangrt.a]
       |
       v
  [Native vOS ELF Executable] ---> Loaded and executed by vOS Kernel
```

**Requirements for Tier 1:**
- **ABI & Target Triple:** Define a stable target configuration (initially leveraging `riscv64-unknown-linux-musl` or `riscv32-unknown-linux-musl` with a custom `vOS` sysroot, and later registering a dedicated `vos` OS enum in LLVM/Clang if custom conventions diverge from Linux).
- **Compiler Support Libraries:** Cross-compile LLVM `compiler-rt` builtins (`libclang_rt.builtins.a`) so LLVM-generated code has soft-float, 128-bit arithmetic, and atomic helpers.
- **vLang Runtime (`libvlangrt`):** Bind vLang's standard library (memory allocation, I/O, process control, error handling) against `musl`'s POSIX/C interfaces and `vOS`-specific extensions.
- **Kernel-Side vLang Adoption (Optional):** Because LLVM can emit freestanding RISC-V object files (`-ffreestanding`), vLang can also be used for kernel modules or core kernel subsystems once the vLang compiler supports freestanding/no-runtime code generation and inline assembly or FFI.

#### Tier 2: Native Hosting of LLVM and the vLang Compiler on `vOS`

In this tier, the vLang compiler and LLVM libraries execute directly inside `vOS` user space (self-hosting):

**Additional Requirements for Tier 2:**
- **64-Bit Virtual Memory & Demand Paging:** RV64 (Sv39) with `mmap`/`munmap`, copy-on-write `fork` (or `posix_spawn`), and reliable physical page reclamation.
- **C++ Runtime Stack:** Because LLVM is written in modern C++, hosting it requires cross-compiling `libunwind`, `libc++abi`, and `libc++` on top of `musl`.
- **POSIX Process & File System Completeness:** Hierarchical VFS, persistent writable file system (e.g., ext2 or FAT32 over VirtIO-blk), pipes, `execve`, `waitpid`, environment variables, and basic `pthread` support (or single-threaded LLVM builds with `LLVM_ENABLE_THREADS=OFF` as an intermediate milestone).

---

## 3.5 Adopted Architecture Decision Records (ADRs)

The following foundational design choices have been formally ratified to guide Phase 2 and beyond:

| ID | Topic | Decision | Engineering Rationale & Implications |
| :--- | :--- | :--- | :--- |
| **ADR-01** | **Target ISA** | **RV64 (`Sv39`, `rv64imac` kernel)** | Eliminates 32-bit virtual address space ceilings early and aligns with upstream `musl`, LLVM, and QEMU testing. |
| **ADR-02** | **Kernel Architecture** | **Monolithic Kernel** | Memory management, scheduling, VFS, and core drivers reside in supervisor mode (`S-mode`), minimizing IPC overhead and accelerating bring-up toward `musl` and LLVM. |
| **ADR-03** | **POSIX & Syscall ABI** | **Pragmatic POSIX / Linux-RISC-V ABI** | Kernel syscall numbers, `errno` semantics, and core structs align with Linux `asm-generic/unistd.h` so `musl` and LLVM cross-compilation integrate with minimal patching. |
| **ADR-04** | **Process Creation Model** | **Full `fork`/`execve`, with native `spawn` as a fast path** (revised in Phase 9) | POSIX requires `fork()`, so it is a first-class primitive; `SYS_vos_spawn` remains for callers that need no copy. Originally: processes are created directly from executables without requiring full `fork()` + copy-on-write (COW) page duplication. In `musl`, `posix_spawn` can either map to a dedicated `vOS` spawn syscall or a minimal `vfork`+`execve` path, avoiding `fork()` complexity and multithreaded fork hazards. |
| **ADR-05** | **Storage & Filesystem** | **Adopted: Custom `vFS` over VirtIO-blk (now v3, see Phase 10)** | Abstract VFS (`vnode`/`vnode_ops`) decouples syscalls from storage backends. Persistent storage uses a custom 4 KiB-block `vFS v1` filesystem (`kernel/fs/vfs_disk.c`, `toolchain/mkvfs.py`) over QEMU `virt` VirtIO-blk MMIO (`kernel/drivers/virtio_blk.c`), mounting `/disk`, `/bin`, and `/home` persistently across reboots while keeping `/tmp` in RAM. |
| **ADR-06** | **vLang (ex-L25) Language Role** | **C Kernel + Co-Designed vLang First-Party Userland** | The kernel remains compact, freestanding C. User space is brought up with C + `musl` + LLVM first, while **vLang** (`Voltline/vLang`, `vlangc`, `.vl`, evolved from `L25-Compiler`) is co-developed in parallel with modern syntax, C FFI (`extern "C" func`), and `import os;` runtime bindings as the first-party userland language for `vOS`. |

---

## 4. Phased Development Roadmap

### Phase 0: Baseline Hardening, RV64 Migration, and Build Modernization (Completed)
- Migrated core types, CSR helpers, 32-slot 16-byte-aligned `trap_frame`, trap entry (`sd`/`ld`), linker script alignment, and `printf` (`%ld`/`%lu`/`%lx`/`%p`) to RV64 (`lp64`).
- Resolved baseline defects in `kernel/common.c` (`printf` `case 'x'` `break`, `INT64_MIN` handling) and `kernel/trap.c`.
- Removed tracked build outputs (`kernel.elf`, `kernel.map`) and legacy `old_kernel.c`; updated `.gitignore` for `build/` and `sysroot/`.
- Replaced the hardcoded `run.sh` compilation step with a `Makefile` supporting separate `build/` artifacts.

### Phase 1: Memory Management (Completed)
- Implemented a bitmap-based 4 KiB physical page frame allocator (`kernel/mm/pmm.c`) managing 64 MiB of contiguous RAM (`__free_ram..__free_ram_end`) with single/multi-page allocation, zero-fill, bounds checking, and double-free detection.
- Implemented RISC-V Sv39 three-level page tables (`kernel/mm/vmm.c`) with W^X kernel section mapping, dynamic mapping/unmapping, page-table walk translation, and validated user-memory copy helpers (`copy_from_user`, `copy_to_user`, `copy_str_from_user`).
- Implemented a coalescing free-list kernel heap allocator (`kernel/mm/kheap.c`: `kmalloc`, `kzalloc`, `kfree`).
- Added headless QEMU boot and self-test runner (`tests/smoke.py`, `make test`).

### Phase 2: Traps, Timers, Processes, and User Mode (Completed)
- Upgraded `kernel/trap.c` with the `sscratch` U-mode/S-mode kernel stack swap protocol, full `sepc`/`sstatus` preservation across context switches, and interrupt/exception dispatch.
- Enabled supervisor timer interrupts via OpenSBI `TIME` extension (`sbi_set_timer`, 10 ms timeslice on QEMU `virt` 10 MHz clock).
- Implemented Process Control Blocks, RV64 callee-saved context switching, isolated per-process Sv39 address spaces (`vmm_create_user_table`), and round-robin scheduling (`kernel/proc.c`).
- Implemented a static ELF64 RISC-V loader (`kernel/elf.c`) with boundary-page permission merging and W^X segment mapping.
- Added initial Linux-aligned RISC-V user syscalls (`SYS_write`, `SYS_exit`, `SYS_exit_group`, `SYS_sched_yield`, `SYS_getpid`) with page-table-validated user memory reads, verified via two concurrent U-mode ELF64 processes (`user/hello.c`) in `make test`.

### Phase 3: Syscall ABI, Abstract VFS, and Process Spawning (Core Completed)
- Implemented an abstract VFS (`kernel/fs/vfs.c`) with `vnode`/`vnode_ops`, in-memory `tmpfs`, `/dev/console`, `/dev/null`, and read-only embedded executable registration (`/bin/init`, `/bin/hello`).
- Added per-process file descriptor tables (`fds[32]` with stdio pre-opened on `/dev/console`), `brk` user heap management, anonymous `mmap`/`munmap`, and `SYS_vos_spawn` + `SYS_wait4` child reaping (ADR-04).
- Expanded the Linux-RISC-V syscall dispatcher (`kernel/core/syscall.c`): `ioctl`, `openat`, `close`, `lseek`, `read`, `write`, `writev`, `fstat`, `exit`, `exit_group`, `set_tid_address`, `clock_gettime`, `sched_yield`, `getpid`, `brk`, `munmap`, `mmap`, `wait4`, and `vos_spawn`.
- Reorganized repository into modular directories (`kernel/{include,arch/riscv,core,mm,proc,fs}`, `user/{include,linker,apps}`) and verified end-to-end via `user/apps/init.c` in `make test`.
- Completed persistent storage (ADR-05): implemented VirtIO-blk MMIO driver (`kernel/drivers/virtio_blk.c`), custom 4 KiB-block persistent `vFS v1` (`kernel/fs/vfs_disk.c`, `toolchain/mkvfs.py`), full user address-space reclamation (`vmm_destroy_user_table`), and multi-argument `SYS_vos_spawn(path, argv)`. Removed embedded kernel `.incbin` user binaries in favor of booting `/bin/init` directly from `build/disk.img`, verified with a two-boot reboot persistence test in `make test`.

### Phase 4: `musl` C Library Bring-Up (Completed)
- Added Linux RISC-V psABI initial user stack setup (`argc`, `argv`, `envp`, `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`, `AT_RANDOM`), enabled user-mode FPU (`SSTATUS_FS_INITIAL` for `rv64gc` / `lp64d`), and expanded kernel syscalls (`fcntl`, `readv`, `uname`, `mprotect`, `madvise`, `getppid`, `getuid`/`geteuid`/`getgid`/`getegid`, `gettid`, `rt_sig*`).
- Added reproducible cross-compilation scripts (`toolchain/build_musl.sh` and `toolchain/build_builtins.sh`) building static RV64 `musl 1.2.5` (`libc.a`, `crt*.o`) and LLVM `compiler-rt` builtins (`libclang_rt.builtins.a`) into `sysroot/usr/`.
- Verified end-to-end via a standard C userland test binary (`user/apps/musl_test.c`, `/bin/musl_test`) exercising `printf`, `uname`, `malloc`/`realloc`/`free`, `fopen`/`fprintf`/`fseek`/`fread`/`fclose` on `tmpfs`, hardware double-precision floating-point formatting (`snprintf`), and `clock_gettime` in `make test`.

### Phase 5: LLVM Target Support, vLang (ex-L25) Integration, and Interactive Shell (Completed)
- Added `toolchain/vos-cc` (Clang + `ld.lld` cross-compilation wrapper targeting `riscv64-unknown-linux-musl` + `sysroot/` + `libclang_rt.builtins.a` + `libl25rt.a`).
- Added `toolchain/build_l25rt.sh` and `toolchain/l25_vos_stubs.c` to cross-compile the vLang/L25 C runtime (`l25_vector`, `l25_map`, `l25_gc`, `l25_deque`, `l25_queue`, `l25_clock`, `l25_stdlib`, `l25_string`, `l25_os`) into `sysroot/usr/lib/libl25rt.a`.
- Evolved `L25-Compiler` into the standalone **vLang** repository (`Voltline/vLang`, compiler `vlangc`, extension `.vl`) with free top-level syntax, semicolon-free block statements, `else if`, `continue`, compound assignments (`+=`/`-=`/`*=`/`/=`), `bool`/`byte`/`i64`/`void` + `let` type inference, `/* ... */` comments, `extern func` C FFI, and `import os;` (`argc`/`argv`, `getenv`, `getcwd`, file/directory I/O, `spawn`).
- Added `toolchain/vlang-vos` (and legacy `toolchain/l25-vos`) and verified native vLang (`/bin/vlang_tool`, `user/apps/vlang_tool.vl`) and legacy L25 (`/bin/l25_hello`) binaries running on `vOS`.
- Implemented QEMU `virt` NS16550A UART0 RX console input and full POSIX VFS/vFS v1 operations (`getdents64`, `getcwd`, `chdir`, `mkdirat`, `unlinkat`, `renameat`/`renameat2`, `newfstatat`, `truncate`/`ftruncate`, `pipe2`, `dup`/`dup3`, `SYS_vos_spawn_ex` with `envp` and inherited stdio).
- Implemented an interactive `musl`-linked shell (`user/apps/sh.c`, `/bin/sh`) supporting `help`, `pwd`, `cd`, `ls`, `mkdir`, `rm`, `rmdir`, `mv`, `stat`, `cat`, `echo`, `export`, `env`, `uname`, `pid`, `clear`, `exit`, `PATH`-based executable lookup, `<`/`>`/`>>` redirection, multi-stage pipelines (`|`), and external utilities (`/bin/wc`, `/bin/grep`, `/bin/vlang_tool`, `/bin/l25_hello`), verified end-to-end with two-boot persistence in `make test`.

### Phase 6: Native Toolchain and End-to-End Self-Hosting (Completed)
- Cross-compiled LLVM 19.1.7 `libunwind.a`, `libc++abi.a`, and `libc++.a` (`toolchain/build_libcxx.sh`, `toolchain/vos-cxx`, including `std::filesystem`, `<future>`, `<mutex>`, `<random>`, and `__cxa_thread_atexit`; libc++abi and libunwind with threads, so function-local statics are guarded by a futex and exceptions are per thread) against RV64 static `musl` into `sysroot/usr/{include/c++/v1,lib}` and verified standard C++20 userland execution (`/bin/cpp_test`: `<iostream>`, `<fstream>`, STL, RTTI `dynamic_cast`, and `libunwind` exception unwinding + RAII).
- Upgraded persistent storage to **`vFS v2`** (`double_indirect` blocks up to 4 GiB per file, 512 inodes, 112 MiB disk image mounting `/bin`, `/home`, `/usr`), expanded PMM physical RAM to **256 MiB** (QEMU `-m 512M`), expanded user stack to 1 MiB and kernel stack to 16 KiB, switched ELF loading buffers to page-allocated PMM memory, and added `pread64`/`pwrite64`, `MAP_PRIVATE` file-backed `mmap`, `sigaltstack`, `fchmod`/`fchmodat`, and `fsync`/`fdatasync`.
- Cross-compiled minimal single-threaded RV64 LLVM 19.1.7 core libraries (`toolchain/vos-riscv64.cmake`; built by `toolchain/build_llvm_tree.sh` since Phase 19), native RV64 **`/bin/vlangc`** (`toolchain/build_vlangc_target.sh`, 3.9 MiB), native RV64 **`/bin/llc`** (35 MiB), and native RV64 **`/bin/ld.lld`** (42 MiB).
- Verified **full end-to-end native compilation and execution inside `vOS`** in `make test`: `/bin/vlangc /home/calc.vl -emit-ir -o /tmp/calc.ll` → `/bin/llc ... -filetype=obj` → `/bin/ld.lld -static ... -o /tmp/my_calc` → `/tmp/my_calc 100 + 234` (`334`), alongside two-boot persistence verification.

---

## 5. Proposed Repository and Sysroot Layout

To maintain clear separation between kernel internals, user space, third-party runtimes, and toolchain artifacts, the repository should evolve toward the following layout:

```
vOS/
├── docs/                  # Architecture specs, ABI docs, and roadmaps
├── kernel/                # Kernel source (arch/riscv64, core, mm, proc, fs, drivers, net)
├── user/                  # Native user-space programs (init, shell, vLang utilities)
├── libs/                  # Internal libraries (libvos, vLang runtime bindings)
├── third_party/           # Submodules or build recipes (musl, compiler-rt, etc.)
├── toolchain/             # Cross-compilation configs, linker scripts, LLVM target wrappers
├── tests/                 # Automated QEMU integration and syscall tests
├── build/                 # Generated objects, kernel.elf, disk images (gitignored)
└── sysroot/               # Target headers and libraries for LLVM/vLang (gitignored)
    └── usr/
        ├── include/       # musl & vOS public headers
        └── lib/           # crt1.o, crti.o, crtn.o, libc.a, libclang_rt.builtins.a, libvlangrt.a
```

---

## 6. Key Technical Risks and Mitigations

| Risk | Impact | Mitigation |
| :--- | :--- | :--- |
| **RV32 Address Space Ceiling** | Prevents native hosting of LLVM and limits memory-mapped workloads. | Migrate the kernel to RV64 (Sv39) in Phase 0/1 while the codebase is still small. |
| **`musl` Syscall Surface Creep** | Subtle crashes when `musl` invokes unimplemented Linux syscalls (e.g., `writev`, `set_tid_address`, `rt_sigprocmask`). | Log every unimplemented syscall with its number and caller `sepc`; return `-ENOSYS` cleanly rather than panicking so `musl` fallback paths can execute. |
| **C++ Runtime Complexity for Native LLVM** | `libc++`, `libc++abi`, and `libunwind` introduce significant porting overhead. | Strictly separate Tier 1 (cross-compiled vLang apps on `vOS`) from Tier 2 (native LLVM hosting); validate Tier 1 completely before tackling C++ runtimes. |
| **Regression Risk Without Automated Testing** | Kernel changes silently break boot, traps, or user-space ABI. | Establish headless QEMU smoke tests with timeout and serial output assertions in Phase 0, expanding into syscall test suites in Phase 3–4. |

---

### Phase 7: One-Command Self-Hosting, Multi-Core SMP/Threads/Signals, and Networking (Completed)
- **One-Command Native `vlangc` Driver:** Added `VOS_NATIVE_DRIVER` support to `vLang` (`src/main.cpp`, enabled in `toolchain/build_vlangc_target.sh`) so running `vlangc /home/calc.vl -o /tmp/my_calc_1cmd` inside `vOS` automatically spawns `/bin/llc` + `/bin/ld.lld` against `/usr/lib` and cleans up temporary IR/object files. Added `SYS_readlinkat` and `SYS_sched_getaffinity` for `vLang` PR #3 multi-file module loading and runtime CPU detection.
- **Multi-Core SMP, POSIX Threads, and Signals:** Implemented OpenSBI HSM secondary hart bring-up (`kernel/core/smp.c`, per-CPU state, interrupt-safe spinlocks, S-mode `tp` hartid save/restore across U-mode traps), shared `struct proc_group` address-space/FD/signal tables, `SYS_clone` + `SYS_futex` + `SYS_nanosleep`/`SYS_clock_nanosleep`, and W^X `USER_SIGTRAMP_VA` POSIX signal delivery (`SYS_kill`/`SYS_tkill`/`SYS_tgkill`/`SYS_rt_sigaction`/`SYS_rt_sigprocmask`/`SYS_rt_sigreturn`). Verified under QEMU `-smp 2` via `/bin/smp_test` (4 concurrent `pthread` workers with `pthread_mutex` contention + `SIGUSR1` handler/sigreturn).
- **VirtIO-Net, TCP/IP Stack, and vLang `import net;`:** Implemented VirtIO-net MMIO driver (`kernel/drivers/virtio_net.c`), lightweight Ethernet/ARP/IPv4/ICMP/UDP/TCP protocol stack (`kernel/net/net.c`) with both VirtIO-net and loopback (`127.0.0.1`) paths, VFS `VNODE_SOCKET` integration, and POSIX socket syscalls (`socket`, `bind`, `listen`, `accept`/`accept4`, `connect`, `getsockname`, `getpeername`, `sendto`, `recvfrom`, `setsockopt`/`getsockopt`, `shutdown`). Enabled `l25_thread.c`, `l25_channel.c`, and `l25_net.c` in `sysroot/usr/lib/libl25rt.a` and verified VirtIO-net gateway ICMP ping (`10.0.2.2`) plus native vLang `import net;` + `spawn` + `defer` UDP & TCP round-trips (`/bin/net_test`) in `make test`.

### Phase 8: Full POSIX Process/Terminal Substrate & GNU Bash 5.2.37 (Completed)
- **Full `fork()` + `execve()` + Shebang (`#!`):** Implemented deep user address-space cloning (`vmm_clone_user_table`), `fork()` via `SYS_clone` without `CLONE_VM` (cloning address space, FDs, `fd_flags`, `cwd`, `sigactions`, `pgid`/`sid`/`umask`), `SYS_execve` with ELF64 validation (`-ENOEXEC` on scripts), `#!` shebang interpreter dispatch, `FD_CLOEXEC` cleanup, and POSIX signal reset semantics.
- **Job Control, `termios`/TTY, `fcntl`, and I/O Multiplexing:** Added process group & session syscalls (`setpgid`, `getpgid`, `getsid`, `setsid`, `umask`), `wait4` with `WNOHANG` and process-group/signal status encoding, process-group `kill`, complete `fcntl` (`F_DUPFD`, `F_DUPFD_CLOEXEC`, `F_GETFD`/`F_SETFD`, `F_GETFL`/`F_SETFL`), `/dev/tty` with canonical & raw `termios` modes (`TCGETS`/`TCSETS*`/`TIOCGPGRP`/`TIOCSPGRP`/`TIOCGWINSZ`/`FIONREAD` and Ctrl-C `SIGINT`), `ppoll`/`pselect6`, `faccessat`/`faccessat2`, `gettimeofday`, `getrandom`, `times`, `getrusage`, and `statfs`.
- **Full `ncurses 6.5` + `GNU Bash 5.2.37`:** Added reproducible cross-compilation script `toolchain/build_bash.sh` building static RV64 `libncurses.a` (with built-in `vt100`/`xterm`/`linux`/`dumb` fallbacks) and full unstripped-feature **GNU Bash 5.2.37** (`--enable-readline`, `--enable-history`, `--enable-job-control`, `--enable-progcomp`, `--enable-array-variables`, `--enable-process-substitution`, `--with-curses`). Verified `/bin/posix_test` and interactive `/bin/bash` (arrays, loops, functions, command substitution, subshell pipelines, and `#!/bin/bash` shebang scripts) end-to-end in `make test`.

---

### Phase 9: POSIX Correctness and Blocking Foundations (Completed)
- **Scheduler and blocking:** `kernel/proc/sched.c` adds sleep/wakeup channels, timeouts, and sleeping mutexes. Pipes, the TTY, sockets, `wait4`, `poll`/`select`, futexes, and sleeps block instead of spinning, and idle harts park in `wfi` until an interrupt or IPI.
- **Interrupts:** PLIC driver for UART and VirtIO-net input. VirtIO-blk completion is still polled, but transfers whole 4 KiB blocks per request. Device registers moved to a kernel-only window so they cannot collide with user address space.
- **Signals:** `kernel/proc/signal.c` implements correct masks, process- and thread-directed signals, `siginfo`/`ucontext` frames in the Linux layout, alternate stacks, `SA_RESTART`, `sigsuspend`, `sigtimedwait`, `ITIMER_REAL`, and stop/continue with `WUNTRACED`/`WCONTINUED`. User faults raise `SIGSEGV`/`SIGILL`/`SIGBUS`/`SIGTRAP` instead of panicking the kernel.
- **Processes:** FPU state is saved per thread; exit status and termination signal are tracked separately; orphans are reaped; `vfork`-style children own their descriptors; `execve` works in multithreaded processes.
- **TTY:** `kernel/drivers/tty.c` provides an interrupt-driven line discipline with Ctrl-C, Ctrl-Z, and Ctrl-\, foreground/background process groups, and `SIGTTIN`/`SIGTTOU`.
- **Networking and time:** Loopback TCP applies back-pressure instead of dropping data, received segments are acknowledged only when in order and stored, half-close works, and `CLOCK_REALTIME` reads the RTC.
- **SMP safety:** file system operations are serialized by a mutex, file and vnode reference counts are atomic, and unmapping in multithreaded processes flushes remote TLBs before pages are reused.
- Verified by `/bin/kernel_test` and scripted interactive job control; `make test` runs its groups in parallel QEMU instances.

### Phase 10: vFS v3 and POSIX File Semantics (Completed)
- **On-disk format:** `kernel/fs/vfs_disk.c` and `toolchain/mkvfs.py` implement vFS v3: 128-byte inodes with owner, group, link count, and nanosecond timestamps; 8192 inodes by default; multi-block bitmaps; packed directory entries with names up to 255 bytes. Older images are not readable and must be rebuilt with `make`. `toolchain/fsckvfs.py` verifies an image, and the smoke tests run it on every disk they used.
- **VFS core:** paths are resolved vnode by vnode instead of as strings, which gives correct symbolic links, `..`, mounts, directory descriptors for every `*at` call, and a working directory that survives renames. vFS is the root file system, with tmpfs on `/tmp` and devfs on `/dev`.
- **Semantics:** hard links, FIFOs, deletion of open files, atomic `rename`, `umask`, permission checks with real, effective, and saved IDs and supplementary groups, set-user-ID execution, sticky directories, `utimensat`, `statvfs`, record locks (released by every close, close-on-exec included, and `EDEADLK` for a wait that would close a cycle), open-file-description locks, and `flock`; lock lists are guarded per bucket of files, and a waiter is woken only by a change on its own file.
- **Devices:** `/dev/fd` (process substitution in Bash), `/dev/std{in,out,err}`, `/dev/zero`, `/dev/full`, and `/dev/urandom` backed by a ChaCha20 generator seeded from the device tree.
- **Descriptors and execution:** a syscall holds references to the files it uses, so another thread can close them safely. `execve` accepts 128 KiB of arguments and requires execute permission.
- **Performance:** a 4 MiB write-through block cache. Native `vlangc` + `llc` + `ld.lld` compilation in the smoke test takes about 10 s instead of over a minute.
- **Known limits:** there is no journal, so a crash in the middle of an operation can leak blocks or inodes; one mutex serializes all file system operations; only regular files and FIFOs can be made with `mknod`; `readdir` does not report `.` and `..`, which POSIX permits.

### Phase 11: BusyBox Userland and Login Environment (Completed)
- **BusyBox 1.37.0:** `toolchain/build_busybox.sh` cross-compiles about 150 utilities selected in `toolchain/busybox.config` into one 490 KiB static binary: core utilities, `sed`, `awk`, `grep`, `find`, `vi`, `less`, `diff`, `patch`, `tar` and compressors, `bc`, `ps`, `top`, `su`, and more. The source is downloaded and checked against a pinned SHA-256; it is GPL-2.0 software and is not part of this repository.
- **System layout:** `/bin` holds Bash (also `/bin/sh`), BusyBox, and the compiler; `/usr/vos/bin` holds first-party vLang tools and test programs and comes last in `PATH`. The original shell is now `/bin/vsh`.
- **Boot:** `/sbin/init` detects the terminal size, sets the host name, starts a login Bash on the controlling terminal, and reaps orphans. Leaving the shell, or running `poweroff`, shuts the machine down through the SBI SRST extension. The old boot-time checks moved to the `boot_test` command.
- **Configuration:** `user/etc` and `user/root` are copied into the image: accounts (`root` and an unprivileged `vos`), profile, prompt, aliases, and Readline settings.
- **Kernel:** procfs with system and per-process files, exact user/system/idle time accounting, load averages, `sysinfo`, `sethostname`, `clock_settime`, `reboot`, and process priorities (recorded, but not yet used by the scheduler).

### Phase 12: Demand-Paged Virtual Memory (Completed)
- **Address spaces:** `kernel/mm/vma.c` describes user memory as a list of regions and populates pages on first access. The layout now offers almost 2 GiB for the program and its heap, about 250 GiB for mappings, and an 8 MiB stack.
- **Copy-on-write:** physical pages are reference counted. `fork` shares all pages and copies one only when it is written, including writes made by the kernel on behalf of a process.
- **Programs and files:** executables are mapped from a page cache, so programs start by loading only the pages they touch, and all instances share them. `MAP_SHARED` file mappings stay coherent with `read` and `write` and are written back by `msync`, `fsync`, `munmap`, and exit. A running program cannot be modified (`ETXTBSY`).
- **Shared memory:** anonymous and `shm_open` memory, with futexes, mutexes, and semaphores that work between processes.
- **Other calls:** real `PROT_NONE`, region splitting for `mprotect`, `munmap`, and `MAP_FIXED`, `MAP_FIXED_NOREPLACE`, `mremap`, and `madvise(MADV_DONTNEED)`.
- **Running out of memory:** writable private memory is accounted for when it is mapped, so `mmap`, `brk`, and `fork` fail with `ENOMEM` instead of panicking the kernel. As a last resort, the process whose page fault cannot be satisfied is killed.
- **Performance:** `fork` + `execve` + `wait` takes about 3 ms under QEMU (previously about 40 ms), and native `vlangc` + `llc` + `ld.lld` compilation in the smoke test about 2.5 s (previously about 12 s).
- Short `writev` calls are now a single operation, which makes musl's buffered output atomic on pipes.
- Verified by `/usr/vos/bin/mm_test`.
- The vLang runtime is now `libvlangrt.a` with `vlang_*` symbols, and all sources use `.vl`; earlier sections of this document mention its former `l25` names. The Makefile rebuilds the vLang compiler and runtime when their sources change.

### First-Party Commands in vLang (Completed)

- vLang gained a simpler syntax (`print`/`println`, f-strings, list literals, `for x in list`) and an `os` module that covers files, metadata, links, processes with pipes, signals delivered through channels, and terminal control. Failures are `error` values.
- `cat`, `head`, `ls`, `mkdir`, `tail`, `tee`, `tree`, `uniq`, and `wc` in `/bin` are now vLang programs (`user/apps/*.vl`, with option parsing in `cli.vl`). To replace another BusyBox applet, add the program to `VLANG_COMMANDS` in the Makefile; the applet stays reachable as `busybox NAME`.
- `/usr/vos/bin/os_test` runs vLang's own `os` module test on vOS.
- Files and directories created on the disk file system start with the current time instead of 1970.

### Phase 13: Terminals, IPC, and Timers (Completed)

- **Terminals:** the line discipline (`kernel/drivers/tty.c`) now serves any number of terminals. It gained `VMIN`/`VTIME`, Ctrl-S/Ctrl-Q flow control, literal input (Ctrl-V), reprint (Ctrl-R), `tcflow`, and `tcflush` in both directions.
- **Pseudo-terminals:** `/dev/ptmx` and `/dev/pts/N` (`kernel/drivers/pty.c`), up to 256 pairs, of which the last 32 free ones are kept for root, with hang-up in both directions and `poll`.
- **Sessions:** each session can have its own controlling terminal. A session leader acquires one by opening it (unless `O_NOCTTY`) or with `TIOCSCTTY`; `/dev/tty` opens it, or fails with `ENXIO`. The foreground group gets `SIGHUP` when the leader exits, and stopped groups that become orphaned get `SIGHUP` and `SIGCONT`. `setpgid` checks its arguments as POSIX requires.
- `/proc/PID/fd` lists the open descriptors, which `ttyname` and `tty` need.
- **Unix domain sockets** (`kernel/net/unix.c`, with the shared layer in `kernel/net/socket.c`): stream, datagram, and sequenced-packet sockets with path, abstract, and unnamed addresses; descriptor and credential passing; flow control, timeouts, and `poll`. `sendmsg`/`recvmsg` and real socket options for both `AF_UNIX` and `AF_INET`.
- **Timers** (`kernel/proc/timer.c`, `kernel/fs/eventfd.c`): POSIX timers (`timer_*`, all three `setitimer` timers), queued real-time signals, `eventfd`, `timerfd`, and `signalfd`. Sleeps and timeouts use nanosecond deadlines and a per-hart programmable timer interrupt instead of the 10 ms tick.
- Verified by `pty_test` (which also drives an interactive Bash on a pseudo-terminal), `unix_test`, and `timer_test` in `/usr/vos/bin`.

### Phase 14: fish (Completed)

- **fish 3.7.1** is cross-compiled by `toolchain/build_fish.sh` with a static PCRE2 10.44 (32-bit code units), the existing ncurses, and `libc++`. `/bin/fish`, `fish_indent`, and `fish_key_reader` are on the disk, with the functions and completions in `/usr/share/fish` and `/etc/fish`; `/etc/shells` lists fish.
- No kernel changes were needed: phase 13's terminals, sessions, and `/proc/PID/fd` were enough. fish runs interactively on the console and on pseudo-terminals with job control (`^Z`, `bg`, `fg`, `^C`), universal variables shared between instances, history, completion, abbreviations, and `SIGWINCH`.
- Two fish 3.7 build files are patched for CMake 4, and two configure checks that need a link step are given their results.
- The `fish` smoke group drives an interactive fish on the console; `pty_test fish` does the same on a pseudo-terminal. The smoke harness now decodes UTF-8 across reads.
- fish 4.9.3, built with vOS's Rust target, replaced fish 3.7.1 on 2027-01-01 (Phase 29, item 1).

### Phase 15: Closing the Known Gaps (Completed)

- **`membarrier`** really orders memory: it sends an interrupt to every other hart and waits until each has run `fence rw, rw` and `fence.i`. The private and `SYNC_CORE` commands need registration, which `execve` drops.
- **`TIOCNOTTY`** also works for processes other than the session leader: they, and children they create later, give up the terminal without affecting the session.
- **Unix sockets that only refer to each other through queued `SCM_RIGHTS` descriptors** are collected: after a close of a socket file that is itself in a queue (other closes skip it), a mark pass finds the sockets whose files are all in queues and cannot be reached from a socket a program still holds, and discards their queues. Each user can keep at most RLIMIT_NOFILE descriptors in queues (`ETOOMANYREFS` past that) and 1/16 of memory in queued messages, and all queues together at most 1/4 (`ENOBUFS` past those); root is held only by the total. `accept` with a full descriptor table fails with `EMFILE` and leaves the connection queued.
- **`AF_INET` `connect`**: non-blocking connects return `EINPROGRESS`, completion shows as `POLLOUT` (with `POLLERR` on failure), and the result comes through `SO_ERROR`; on the loopback too when the listener's accept queue is full, where the connect completes once `accept` makes room (oldest first) and is refused when the listener closes; another `connect` fails with `EALREADY` or `EISCONN`. Blocking connects honour `SO_SNDTIMEO` and are interrupted by signals. The SYN is sent again with back-off for up to 20 s.
- **CPU-time timers** fire within well under a millisecond: CPU-time clocks include the slices running on other harts, and their timers interrupt at the earliest moment the clock can reach the expiry. `clock_nanosleep` supports process CPU-time clocks, timerfds accept `TFD_TIMER_CANCEL_ON_SET`, absolute wall-clock futex waits follow `clock_settime`, ignoring a signal discards its pending instances (queued real-time signals included), and `CLOCK_TAI`, `CLOCK_REALTIME_ALARM`, and `CLOCK_BOOTTIME_ALARM` can be used.
- New cases in `kernel_test`, `pty_test`, `unix_test` (`cycles`, `emfile`, `connect`), and `timer_test` (`cpu-precision`, `cpu-sleep`, `clock-set`, `ignore`). The smoke harness gives the guest a TCP echo service at 10.0.2.100:7.

### Phase 16: A Practical System (Completed)

- **Vim 9.1** (`toolchain/build_vim.sh`): huge features with the built-in terminal, against the static ncurses. Its runtime files, without spell files, translations, and tests, are in `/usr/share/vim/vim91`, and `/usr/share/vim/vimrc` turns on syntax highlighting and filetype plugins. `vi`, `view`, and `vimdiff` start Vim; `xxd` comes with it.
- **vLang in Vim:** the vLang repository's `editors/vim` plugin (filetype detection, highlighting including `f"..."` interpolation, indentation, comment settings) is part of the runtime, so `.vl` files are highlighted out of the box.
- **clang and clang++ 19** (`toolchain/build_llvm_tree.sh`) run on vOS: a single-threaded build with only its architecture's backend that defaults to `ld.lld`, compiler-rt, libunwind, and libc++ and links statically. `/usr` holds the compiler's headers, builtins, `crtbegin`/`crtend`, the libc++ libraries, and musl's headers and libraries; `cc` and `c++` name clang. A C program compiles and links in about 1.5 s under QEMU, C++ with the standard library in about 20 s.
- **More tools:** GNU make 4.4.1, tmux 3.5a (with a static libevent), and htop 3.3.0 (`toolchain/build_tools.sh`) in `/usr/bin`; BusyBox adds `wget`, `httpd`, `telnet`, `nslookup`, `lsof`, `script`, `hexedit`, `ts`, and `sha3sum`. ncurses has built-in entries for `xterm-256color`, `screen`, and `tmux`, since there is no terminfo database. htop is patched to read `/proc/PID/stat` when there is no `task` directory and to survive a NaN CPU share; BusyBox `script` uses `/dev/ptmx`. The kernel adds `prctl` for the process name (`PR_SET_NAME`/`PR_GET_NAME`), which tmux sets.
- fish is the login shell of root and `vos` (`/etc/fish/conf.d/vos.fish` does what `/etc/profile` does for bash), while `/bin/sh` stays bash for scripts and `system()`; init names the shell `-fish` so it starts as a login shell. Smoke boots wait for the fish prompt and then `exec bash -l`, since the steps are written for bash. The disk image is 512 MiB. New smoke groups: `tools` (Vim editing a vLang file, the new applets), `extras` (make, a detached tmux session, htop's process list) and `clang` (C, C++ with exceptions and the standard library, make driving clang), which has longer time limits.

### Phase 17: Multiple Users (Completed)

- **Accounts:** `/etc/shadow` and `/etc/gshadow` (mode 0600) hold SHA-512 (`$6$`) hashes; root and `vos` start with the password `vos`. BusyBox adds `login`, `passwd`, `chpasswd`, `cryptpw`/`mkpasswd`, `adduser`/`deluser`, and `addgroup`/`delgroup`. New users inherit fish as their shell.
- **Set-user-ID BusyBox:** `/bin/busybox` is mode 4755 (mkvfs gained `--mode`); applets that need root, such as `su`, `passwd`, and `login`, keep it, and every other applet drops it as it starts.
- **Login:** init runs `/etc/rc`, prints `/etc/issue`, and runs `login` on the console; when a session ends, the prompt comes back, and `poweroff` turns the machine off. init powers off by exiting, so the kernel's final report covers every shutdown. `login` hands the terminal to the user (`crw------- vos vos /dev/console`) and sets the supplementary groups.
- **Remote logins:** `/etc/rc` starts `telnetd`, and `make run` forwards the host's `127.0.0.1:2323` (`TELNET_PORT`) to it, so several users can be logged in at once. (Since 2027-01-02 telnetd listens on 127.0.0.1 only and logins from the host go through SSH; see Phase 29 item 8.)
- **TCP passive open over VirtIO-net:** a SYN for a listening socket gets a SYN|ACK from a new connection in `SYN_RCVD`, which joins the accept queue on the peer's ACK; a lost SYN|ACK is sent again when the SYN is. Segments for no connection get a RST, so connections to closed ports are refused at once. A closing listener now frees the connections it never accepted, which leaked before. Half-open connections have a queue of their own (64 a listener), where a new SYN takes the place of the oldest, so SYNs that are never completed cannot lock out peers that do complete; a full accept queue drops the SYN, and the peer sends it again.
- **Kernel checks:** `/proc/PID/exe` and `/proc/PID/cwd` can be read only by root and by the user a process runs as, as with its `fd` directory. Device nodes cannot be created by anyone, so `mknodat` needs no new check.
- **Smoke tests** log in as root on every boot and power off at the end. The new `users` group adds a user, checks what she may not read, write, or signal, uses `su` with right and wrong passwords from an ordinary user, changes her password with `passwd`, logs in through telnet from the host with the new password and is refused with the old one, and removes her.

---

### Phase 18: Closing the Kernel Gaps (Done)

An audit after Phase 17 compared vOS with a general-purpose kernel. The items below are ordered by what they unblock; each lands with smoke tests and, where it helps, a ported program that depends on it. Work items within a step are independent unless noted.

**Step 1: capacity (done).** Small fixed tables were the first wall users hit.
- Memory comes from the device tree: the `/memory` node, minus the DTB itself, `/memreserve/` entries, and `/reserved-memory` children. The PMM keeps its bitmap and reference counts at the start of free RAM, sized for what it finds, and the kernel uses up to 4 GiB (`make run MEM=2G`). The kernel owns `0x80000000`–`0x200000000` in every address space (RAM, then a 1 GiB device window), so user `mmap` starts at 8 GiB. The commitment limit counts RAM plus the swap area, since a committed page can live in either, and keeps 1/16 of RAM back for page tables and mapped program text, which grow with memory. A program that commits more than RAM is paged out as it runs, and the last attempt before a victim is chosen waits for a busy address space's lock, so that the one program holding nearly all of the memory can be paged out rather than killed. The kernel heap grows by chunks of pages and returns a chunk once everything in it is freed, keeping 256 KiB free (`Slab` in `/proc/meminfo`).
- Processes and threads are allocated on demand and kept on a list that every scan walks (`for_each_proc`); idle contexts stay static. Up to 4096 exist at once, which `RLIMIT_NPROC` reports. Stopped groups awaiting an orphan check are marked on the group instead of in a 64-bit slot mask.
- Descriptor tables start at 64 entries and double under the group lock, up to `RLIMIT_NOFILE`: soft 1024, hard 4096. `prlimit64`/`setrlimit` change it (raising the hard limit needs root). `dup2`, `fcntl(F_DUPFD)`, `poll`, `select` (whole `fd_set` words, as Linux copies them), `/dev/fd`, and `/proc/PID/fd` handle all of them.
- Up to 1024 IPv4 sockets (their buffers are allocated on use), 256 supplementary groups, and 8 harts (`make run SMP=4`).
- Tests: `kernel_test capacity` (4096 descriptors, `select` and `poll` above 1000, 300 processes at once), `mm_test exhaust` scaled to the RAM size, and the smoke suite with `VOS_SMP=4 VOS_MEM=1G`.
- Left for later: a pid hash table (lookups still walk the list), `RLIMIT_NPROC` per user, `prlimit64` on other processes, and a hash table for TCP connections (Step 3 reworks the socket table).

**Step 2: `epoll` (done).** `epoll_create1`, `epoll_ctl`, `epoll_pwait`, and `epoll_pwait2` (`kernel/fs/epoll.c`), with level- and edge-triggered modes and `EPOLLONESHOT`; `EPOLLEXCLUSIVE` is accepted. An epoll instance is a vnode whose items link into both the instance and the watched `struct file`, so the last close of a file removes it, as on Linux. Nested instances are allowed up to four deep, and loops fail with `ELOOP`. Reported level-triggered items move to the back, so a small `maxevents` still reaches every ready descriptor. `sendfile` came with it, since libevent's buffers use it.
- How it differs from the plan: there is no per-vnode ready list yet. A wait rescans the interest list after each wakeup of the global poll generation, so it costs O(watched descriptors) per wakeup. Edge-triggered items report when any I/O happened since their last report, so they never miss an edge but may report a spurious one. Programs that read until `EAGAIN`, as edge-triggered code must, are unaffected.
- Tests: `kernel_test epoll` covers each mode, the error codes, close and `dup` semantics, nesting, blocking wakeups, timeouts, `EINTR`, and fairness over 400 pipes. libevent 2.1.12's regression suite with the epoll backend passes 309 of 310 tests (38 skipped). The exception, `main/event_pending`, only fails in the first five seconds after boot, because libevent syncs its monotonic and wall clocks every five seconds of uptime.
- tmux stays on `poll`: tmux turns epoll off itself on Linux (`osdep-linux.c` sets `EVENT_NOEPOLL`, because Linux epoll rejects `/dev/null`).
- Left for later: a per-vnode ready list with real edge tracking.

**Step 3: TCP (done).** External connections have a control block (`struct tcb` in `kernel/net/net.c`); loopback connections still write straight into each other's receive ring.
- Retransmission with RFC 6298 timers (SRTT, RTTVAR, an RTO of 200 ms to 60 s with exponential backoff, Karn's rule) for data, SYN, SYN|ACK, and FIN, driven from the timer interrupt (`net_timer_tick`). Twelve unanswered retransmissions end a connection with `ETIMEDOUT`, five for a SYN.
- A 64 KiB send buffer per connection, so `write` returns once data is queued. Segments arriving out of order are kept and joined once the gap fills; duplicate ACKs trigger fast retransmit, then NewReno recovery (RFC 5681/6582) with slow start and congestion avoidance from a ten-segment initial window. Nagle's algorithm unless `TCP_NODELAY`, and zero-window probes.
- All the closing states: FIN_WAIT_1/2, CLOSING, TIME_WAIT (60 s, which resets cannot cut short, RFC 1337), CLOSE_WAIT, and LAST_ACK. A closed socket finishes its connection on its own; a reset is sent instead when unread data remains or `SO_LINGER` has no time, and `SO_LINGER` with a time makes `close` wait. A connection, even in TIME_WAIT, holds its port against `bind` unless `SO_REUSEADDR`.
- MSS (from the 1500-byte MTU, or less if the peer asks) and window scaling (RFC 7323) are negotiated in the SYN; the receive buffer grew to 64 KiB.
- DHCP: `/etc/rc` runs BusyBox `udhcpc`, which talks through an `AF_PACKET` socket and configures the result with `ifconfig` and `route` (`/etc/udhcpc/default.script`). The kernel supports the interface ioctls (`SIOCGIFCONF`, `SIOC[GS]IFADDR`, `NETMASK`, `FLAGS`, `HWADDR`, `INDEX`, `MTU`) and `SIOCADDRT`/`SIOCDELRT` for the default route, and BusyBox now has `ifconfig`, `route`, `netstat`, and `udhcpc`. `/proc/net/dev`, `route`, `tcp`, and `udp` follow Linux's formats.
- Tests: `kernel_test tcpnet` echoes 2 MiB through QEMU, then data with 2% and 5% of segments lost both ways (root writes the rate to `/proc/net/vos_loss`, a vOS addition), checks TIME_WAIT, `SO_REUSEADDR`, and `SO_LINGER`, and a refused connection. The `extras` group renews the DHCP lease and `wget`s a 6 MiB file from an HTTP server on the host.
- How it differs from the plan: the drops come from the kernel's own injector instead of QEMU filters, which have no random-drop mode. Heavier loss works but is slow, because QEMU's user-mode TCP waits at least a second before it retransmits.
- Left for later: SACK, timestamps, delayed ACKs, keepalive probes, `TCP_INFO`, and a hash table for connection lookup.

**Step 4: `ptrace` (done).** `kernel/proc/ptrace.c`, with the stops hooked into signal delivery, the syscall path, `clone`, and `execve`.
- Requests: `TRACEME`, `ATTACH`, `SEIZE`, `PEEKTEXT`/`PEEKDATA`, `POKETEXT`/`POKEDATA`, `GETREGSET`/`SETREGSET` (`NT_PRSTATUS` and `NT_PRFPREG`), `GETSIGINFO`/`SETSIGINFO`, `SETOPTIONS`, `GETEVENTMSG`, `CONT`, `SYSCALL`, `SINGLESTEP`, `LISTEN`, `INTERRUPT`, `KILL`, and `DETACH`. `PEEKUSER` gives `EIO`, as on Linux for RISC-V.
- Stops, each with its Linux `waitpid` status: signal-delivery (the tracer may drop or replace the signal), group stops (as `PTRACE_EVENT_STOP` for seized tracees), syscall entry and exit (the tracer may rewrite the call, or cancel it with number -1), and `FORK`/`VFORK`/`CLONE`/`EXEC` events with `TRACESYSGOOD` and `EXITKILL`. New children of a tracee with those options start traced and stopped. Tracers collect the stops, and the exits of threads and of processes that are not their children, with `wait4`.
- RISC-V has no single-step trap, so `SINGLESTEP` decodes the instruction (branches with the current registers, jumps, compressed forms) and plants a `c.ebreak` at the next one, removed when it hits or when the tracer resumes the tracee another way.
- Writes into a tracee's code go to a private copy of the page and synchronize instruction caches on every hart. Address spaces are reference-counted, so a tracer's access cannot race with the tracee's exit.
- `/proc/PID/maps`, `/proc/PID/mem` (read and write), `/proc/PID/task/TID/`, and `TracerPid:` and the `t (tracing stop)` state in `status`. Also `process_vm_readv`/`process_vm_writev` and `personality()` (stored; it takes effect with address randomization in step 5).
- Access checks: root, or the same user, effective, and saved IDs. A process cannot trace itself, its own threads, or init.
- Ported **strace 6.12** and **gdb 15.2** with gdbserver (`toolchain/build_debug.sh`). Both build against the Linux 6.12 user-space API headers, which `toolchain/install_linux_headers.py` installs from the kernel source into `build/linux-headers`. gdb uses GMP and MPFR and has the TUI. Two build fixes: gdb's `enum-flags.h` uses `std::underlying_type` (clang 20+ rejects the old cast), and `__STDC_ISO_10646__` is passed to the compiler so gdb uses musl's `iconv`.
- Tests: `kernel_test ptrace` (memory, `/proc/PID/mem` and `maps`, rewriting a syscall, single-stepping a loop to its exit, exec and fork events with the grandchild's stops, attach and detach, seize and interrupt), strace following a shell (`tools` group), and a gdb session with a breakpoint, backtrace, `finish`, `next`, and `stepi` on a program compiled by clang on vOS (`clang` group).
- Left for later: hardware watchpoints (RISC-V debug triggers are not available to S-mode under QEMU), `PTRACE_GET_SYSCALL_INFO`, `PTRACE_O_TRACEEXIT`, and seccomp stops. strace falls back to reading registers.

**Step 5: dynamic linking and ASLR (done).**
- The ELF loader (`kernel/proc/elf.c`) takes position-independent executables (`ET_DYN`) as well as static ones, and honours `PT_INTERP`: the dynamic linker goes to a free place in the `mmap` region, and the program starts there. The auxiliary vector adds `AT_BASE`, `AT_ENTRY`, `AT_FLAGS`, `AT_HWCAP` (RV64GC), `AT_CLKTCK`, and `AT_EXECFN`, and `/proc/PID/auxv` shows it.
- musl 1.2.5 and libc++ are also built as shared libraries (`toolchain/build_shared_libs.sh`): `/lib/ld-musl-riscv64.so.1` is musl's `libc.so` and the dynamic linker in one, with `/usr/lib/libc.so` and `/usr/bin/ldd` linked to it, and `/usr/lib/libc++.so.1` contains libc++, libc++abi, and libunwind. The shared musl needs the complex-multiplication builtins (`__muldc3` and friends), which the build compiles from compiler-rt. `dlopen`, `dlsym`, and `LD_LIBRARY_PATH` work.
- clang and clang++ on vOS link dynamically by default, like on Linux; `-static` still gives a static program. Everything prebuilt in the image stays static.
- File mappings already shared clean pages through the page cache (read faults map cache pages, and writes copy them), so a library costs memory once.
- ASLR on every `execve`: position-independent programs within 1 GiB from 4 MiB up (18 bits; less where the program and room for its heap would reach past the brk region's end), the `mmap` region and with it the dynamic linker and libraries within 16 GiB (22 bits), the heap start (13 bits), and the stack top (up to 64 KiB in 16-byte steps). `personality(ADDR_NO_RANDOMIZE)` turns it off and is inherited across `execve`.
- `/proc/PID/maps` names the files of mappings: the kernel keeps the absolute path a regular file was first opened or executed by (not through a symbolic link).
- Tests: `dyn_test`, a position-independent program that links `libdyntest.so`, loads it again with `dlopen`, and checks the auxiliary vector and `/proc/self/maps`; `kernel_test aslr`, which runs it twice with and twice without randomization; and in the `clang` group a shared library and a program built on vOS, `ldd`, and `-static`.
- How it differs from the plan: ncurses stays static only, as nothing in the image links it dynamically. Left for later: `vm.overcommit`-style limits on randomization, `PT_GNU_RELRO` enforcement by the kernel (musl does it with `mprotect`), and a `setarch` command (BusyBox lacks one).

**Step 6: file systems and devices (done).**
- `mount` and `umount2` for root, with a mount table in the VFS that `/proc/mounts` and `/etc/mtab` show. File system types: `tmpfs` (each mount is a new instance, with `mode=`), `proc`, and `devtmpfs`. `MS_REMOUNT` updates the recorded flags; `umount` refuses busy file systems (open files, working directories, mounts inside) with `EBUSY`, and `MNT_DETACH` unmounts them lazily. An unmounted tmpfs frees its memory. `/`, `/dev`, and `/proc` stay. Each tmpfs instance has its own `st_dev`, so `df` finds the right mount and `rename` between them gives `EXDEV`.
- `chroot` (root only): the process's root directory, inherited by children, is where absolute paths start, where `..` stops, and where `getcwd` paths begin.
- `mknod` of character and block device nodes by root, on vFS (the device number is kept in the inode) and tmpfs. Opening such a node outside `/dev` finds the device of that number in a registry that devfs fills (`null`, `zero`, `full`, `random`, `urandom`, `tty`, `ptmx`, `console`); other numbers and block devices give `ENXIO`.
- `inotify` (`kernel/fs/inotify.c`): `inotify_init1`, `inotify_add_watch` (with `IN_MASK_ADD`, `IN_MASK_CREATE`, `IN_ONESHOT`, `IN_ONLYDIR`, `IN_DONT_FOLLOW`), `inotify_rm_watch`, `poll`/`epoll`, and `FIONREAD`. Events: `IN_CREATE`, `IN_DELETE`, `IN_MOVED_FROM`/`IN_MOVED_TO` with a shared cookie, `IN_MOVE_SELF`, `IN_MODIFY`, `IN_ATTRIB`, `IN_OPEN`, `IN_CLOSE_WRITE`/`IN_CLOSE_NOWRITE`, `IN_DELETE_SELF`, `IN_IGNORED`, `IN_UNMOUNT`, and `IN_Q_OVERFLOW`; identical events in a row merge.
- `splice` (one end a pipe, with offsets on the other) and `copy_file_range` between regular files; `sendfile` came with step 2.
- BusyBox gained `mount`, `umount`, `chroot`, `inotifyd`, `setarch`, and `linux64`.
- Tests: `kernel_test mount`, `chroot`, `mknod`, `inotify`, and `splice`, and in the `extras` group a tmpfs mounted and unmounted from the shell with `df`, `inotifyd`, a device node, and `setarch -R`.
- How it differs from the plan: vFS images on further VirtIO disks need the disk driver and vFS to support more than one instance, and `pivot_root` needs mount namespaces, so both wait (`pivot_root` gives `EINVAL`). Mount flags are recorded and shown but not enforced (`ro`, `nosuid`, `nodev`, `noexec`). A directory watch reports changes of the directory itself, not `IN_MODIFY`/`IN_OPEN`/`IN_CLOSE_*` of the files in it, because vOS files do not know their parent. Bind mounts and `tee` are not there yet.

**Step 7: IPC and scheduling (done).**
- System V IPC in `kernel/proc/ipc.c`: shared memory (`shmget`/`shmat`/`shmdt`/`shmctl`, backed by an anonymous tmpfs file mapped `MAP_SHARED`; attachments are inherited by `fork`, dropped by `exec` and exit, and counted in `shm_nattch`; `IPC_RMID` waits for the last detach), message queues (`msgget`/`msgsnd`/`msgrcv`/`msgctl`, with type selection, `MSG_NOERROR`, `MSG_EXCEPT`, and blocking on full or empty queues), and semaphore sets (`semget`/`semop`/`semtimedop`/`semctl`, with atomic multi-operation updates, `GETNCNT`/`GETZCNT`, and `SEM_UNDO` applied at exit). Owner and mode bits are checked, `IPC_RMID` wakes waiters with `EIDRM`, and `IPC_INFO`/`*_INFO`/`*_STAT` feed BusyBox `ipcs`; `ipcrm` removes objects. Each kind has 32 slots.
- POSIX message queues in `kernel/fs/mqueue.c` (`mq_open`, `mq_unlink`, `mq_timedsend`, `mq_timedreceive`, `mq_getsetattr`, `mq_notify` with `SIGEV_SIGNAL`/`SIGEV_NONE`): prioritized, pollable descriptors with real-time deadlines and `O_NONBLOCK`.
- Scheduling: `sched_setaffinity`/`sched_getaffinity` (a thread runs only on harts in its mask, and moves at once when its own mask excludes the current hart; `getcpu` reports the hart), and `SCHED_FIFO`/`SCHED_RR` priorities 1–99 for root, which always run before normal threads (FIFO keeps the hart until it blocks or a higher priority arrives); `SCHED_BATCH`/`SCHED_IDLE` are accepted as normal. Policy and mask are inherited. BusyBox `taskset` and `chrt` work.
- `getrusage` for `RUSAGE_SELF`, `RUSAGE_THREAD`, and `RUSAGE_CHILDREN`, with CPU times, peak resident set (`ru_maxrss`), page faults (`ru_minflt`), and voluntary and involuntary context switches; `wait4` reports the child's.
- Differences from Linux: no mqueue file system to mount (queues are not visible under `/dev/mqueue`), `mq_notify` has no `SIGEV_THREAD` (musl does that over netlink), no `MSG_COPY`, `SHM_LOCK`, or `SHM_HUGETLB`, and `ru_majflt` is always 0. utmp/wtmp is left out: musl's utmpx functions are stubs, and nothing in vOS reads the files yet.

**Deliberately later:** capabilities, namespaces, cgroups, and seccomp (containers); loadable modules; `io_uring`, `bpf`, and `perf_event_open`; drivers for real hardware (PCI, NVMe, USB) and booting outside QEMU; suspend.

### Phase 19: AArch64 Port (Done)

Before this phase vOS ran only on RISC-V 64. On an Apple Silicon host that meant TCG emulation; an AArch64 build runs under QEMU with HVF (or any KVM host) at close to native speed, which also fixes most of the slow native compiling, and it opens the way to real ARM boards. RISC-V stays a first-class target: both architectures are built and smoke-tested.

**Survey (2026-12-24).**
- Outside `kernel/arch/riscv/` (313 lines), RISC-V shows up in about 330 places:
  - `syscall.c` (215, nearly all `f->a0`…`f->a7` trap-frame accesses);
  - `vmm.c` (24, PTE format and `satp`);
  - `smp.c` (21: `tp`, SBI IPIs, remote fences, and hart start; `fence.i`; `wfi`);
  - `signal.c` (14, the signal frame);
  - `vma.c` (14, PTE bits);
  - `ptrace.c` (11, register sets);
  - `proc.c` (11, the user entry registers);
  - `kernel.c` (7);
  - `sched.c` (6: context switch, FP save, SBI timer);
  - a few headers.
- The rest of the kernel (about 25,000 lines) is already architecture-neutral.
- AArch64 Linux uses the same generic system call table as RISC-V (`asm-generic/unistd.h`), with the same `stat`, `timespec`, and socket layouts. System call numbers and almost all of `syscall.c` stay shared. What differs:
  - the signal frame (`sigcontext` with FP/SIMD records);
  - the `ptrace` register sets (`user_pt_regs`);
  - `HWCAP`, the ELF machine (`EM_AARCH64`, 183), and `riscv_flush_icache`.
- Nothing needs downloading.
  - The host already has `qemu-system-aarch64`, and Homebrew LLVM 23 targets AArch64.
  - All third-party sources (musl, LLVM, BusyBox, bash, fish, Vim, gdb, Linux 6.12 headers) are in `build/third_party`.
  - Rebuilding them for AArch64 costs build time only. On-device clang is the longest build.

**Design decisions.**
- `kernel/arch/riscv64/` and `kernel/arch/aarch64/` each provide the same interface, `kernel/include/arch.h`:
  - boot entry and linker script;
  - trap entry and exit, and the trap frame with accessors (`arch_syscall_nr`, `arch_syscall_arg`, `arch_set_return`, user PC/SP/TLS);
  - context switch and lazy FP;
  - MMU (PTE encoding from architecture-neutral flags, TLB maintenance, address-space switch);
  - instruction-cache synchronisation (`fence.i` on RISC-V; `dc cvau`/`ic ivau` on AArch64);
  - per-CPU pointer, IPIs, CPU start, idle, timer, and the interrupt controller (PLIC or GICv3);
  - console UART (8250 or PL011);
  - signal frames, `ptrace` register sets, `HWCAP`, and power off.
- **AArch64 uses a 39-bit address space** (4 KiB granule, three levels, `T0SZ = 25`), the same as Sv39. User layout, ASLR ranges, and `mm` code stay identical. 48 bits can come later if needed.
- The kernel keeps its identity map of RAM. On QEMU `virt`, AArch64 RAM starts at `0x40000000` instead of `0x80000000`, so the RAM base, its limit, and `USER_BRK_LIMIT` (which equals the RAM base) come from each platform's `platform.h` and linker script.
- Builds go to `build/` for RISC-V, unchanged, so the running `build/disk.img` keeps working, and to `build/aarch64/` for AArch64. `ARCH ?= riscv64` selects the target. The toolchain scripts and `vos-cc`/`vos-cxx`/CMake files take the triple from `ARCH`.

**Step 1: an architecture layer, on RISC-V alone (done).** Everything RISC-V-specific now sits in `kernel/arch/riscv64/`, behind `kernel/include/arch.h`. No instruction, CSR, SBI call, or register name is left in the portable kernel.
- `arch_impl.h` holds the inline part:
  - the trap frame and `cpu_context`;
  - the system call ABI (`arch_syscall_nr`, `arch_syscall_arg`, `arch_syscall_set_ret`) and user PC/SP/TLS access;
  - interrupt masking, the per-CPU id, barriers, and instruction sync;
  - the time base with `arch_ticks_to_ns`/`arch_ns_to_ticks`, because the AArch64 generic timer does not divide 1 GHz evenly;
  - PTEs built from neutral flags (`pte_make`, `pte_table`, `pte_pa`, `pte_flags`), TLB flushes, and `arch_mmu_switch`.
- `platform.h` holds the QEMU `virt` memory map: RAM base and limit, the MMIO window, device addresses and IRQs, `PLAT_MMIO_REGIONS`, and `USER_BRK_LIMIT`.
- `sigframe.h` holds the `rt_sigframe`/`ucontext` layout.
- The arch C files:
  - `entry.c`: trap entry and exit; it decodes `scause` into calls to the portable `core/trap.c` (`trap_syscall`, `trap_user_fault`, `trap_timer`, `trap_device_irq`);
  - `cpu.c`: boot, context switch, and FP;
  - `sbi.c`: console, timer, IPIs, remote fences, hart start, reset, and the RTC;
  - `plic.c`;
  - `signal.c`: frame save and restore, handler entry, and the trampoline;
  - `ptrace.c`: register sets and the planted `c.ebreak` single step.
- The NS16550 UART moved out of `tty.c` into `drivers/uart_ns16550.c`.
- The Makefile takes `ARCH ?= riscv64` and uses `kernel/arch/$(ARCH)/` for sources, include path, and linker script.
- Behaviour is unchanged: the same boot log apart from the `[INIT] VMM enabled:` and `Welcome to vOS (riscv64)!` lines, and every smoke group passes.

**Step 2: the AArch64 kernel (done).** `kernel/arch/aarch64/` implements `arch.h` for QEMU `virt` with `gic-version=3`. It boots under TCG and, on Apple Silicon, under HVF.
- **Boot (`cpu.c`).** The kernel is a Linux arm64 Image: `build/aarch64/kernel.img`, made by `llvm-objcopy`, with `text_offset` 2 MiB, so it is linked at `0x40200000`. QEMU enters at EL1 with the MMU off and `x0` holding the device tree. A static `boot_l1` table maps RAM and the MMIO window as 1 GiB blocks, and the MMU is on before any C code runs. `vmm_init()` then builds the real 4 KiB tables, as on RISC-V.
- **MMU.** 39-bit addresses (`T0SZ = 25`), three levels, `TTBR0_EL1` only, no ASIDs: a TLB flush on every switch, as with `satp`.
  - `pte_make()` encodes the neutral flags as AP, PXN/UXN, AF, nG, and AttrIndx (normal or device memory). R, D, and "leaf" live in software bits, so `pte_flags()` reads back exactly what was set.
  - Entries without the valid bit keep their address and flags for `PROT_NONE`.
- **Traps (`entry.c`).** The `VBAR_EL1` vectors share one save path. `SP_EL1` stays the thread's kernel stack, and `TPIDR_EL0` (user TLS) is part of the frame. `TPIDR_EL1` holds the CPU number. ESR decoding maps SVC, data and instruction aborts, alignment faults, BRK, and software step to the portable `trap_*` calls.
- **FP/SIMD.** The kernel is built with `-mgeneral-regs-only`, so user registers stay live across traps. `arch_fp_save()` stores `q0`–`q31`, FPSR, and FPCR in the layout of `user_fpsimd_state`.
- **Interrupts and time.**
  - GICv3 (`gic.c`): device SPIs go to the boot CPU; each CPU's redistributor takes SGI 0 (IPIs) and the virtual timer (PPI 27); the CPU interface is the `ICC_*` system registers.
  - The time base is `CNTFRQ_EL0` (62.5 MHz under TCG, 24 MHz under HVF). Tick/ns conversion multiplies by a 32.32 fixed-point factor.
- **Platform (`platform.c`).**
  - PSCI over `hvc` starts CPUs and powers off or resets.
  - The PL031 RTC gives wall-clock time, and the PL011 UART (`drivers/uart_pl011.c`) is the console.
  - TLB and I-cache invalidation are broadcast (`tlbi vmalle1is`, `ic ialluis`), so no IPIs are needed. When the kernel writes code (file pages, ptrace pokes), `arch_code_written()` cleans the data cache first.
- **User ABI.**
  - Signal frames and `ptrace` register sets use the Linux arm64 layouts: `sigcontext` with an `fpsimd_context` record and a frame record for unwinders; `user_pt_regs` and `user_fpsimd_state`.
  - `struct sigaction` has `sa_restorer`.
  - `O_DIRECTORY` and `O_NOFOLLOW` take AArch64's values. musl always passes `O_LARGEFILE`, which the generic values would read as `O_NOFOLLOW`.
  - `PTRACE_SINGLESTEP` uses the hardware software-step exception. `MDSCR_EL1.SS` is set only while a stepping thread returns to user mode.
- **Portable changes.**
  - Signal frames are allocated on the heap, because the AArch64 frame (4.7 KiB) is too large for the kernel stack.
  - `pmm_init()` marks reserved ranges inside RAM (QEMU's DTB sits 128 MiB into RAM) as in use, instead of ending RAM below them.
  - VirtIO slot count and stride come from `platform.h` (32 slots of 512 bytes on AArch64).
  - RISC-V gained `riscv_flush_icache` (system call 259) for `__clear_cache()`.
- **Builds and tests.**
  - `make ARCH=aarch64` builds everything under `build/aarch64/`, including its own musl and compiler-rt sysroot; `toolchain/vos-cc`, `build_musl.sh`, and `build_builtins.sh` take `VOS_ARCH`.
  - Until Step 3, the disk image was a bring-up image (now `make bringup`): `/sbin/init` is `user/apps/test_init.c`, which runs the C test programs and powers off.
  - With 1, 2, and 4 CPUs, under TCG and HVF, `musl_test`, `smp_test`, `timer_test`, and `unix_test` pass, and so do 28 of the 30 `kernel_test` cases (ptrace single step, signals, threads, FPU, epoll, TCP, IPC, mounts), 9 of 10 in `mm_test`, and 22 of 24 in `fs_test`.
  - What failed needed programs that Step 3 brought: BusyBox `true`, bash, fish, the vLang `calc`, and the dynamic linker.
  - `make ARCH=aarch64 run` uses `-accel hvf -cpu host` on Apple Silicon, otherwise `-accel tcg -cpu cortex-a76`.
- **Left for later.**
  - Break-before-make when a live entry changes its page (copy-on-write). QEMU and the Apple cores tolerate it.
  - The `NT_ARM_TLS` and `NT_ARM_SYSTEM_CALL` regsets: gdb wants the first. The system call number is still taken from `x8` after a ptrace stop.

**Step 3: userland (done).** `make ARCH=aarch64` builds the same disk image as on RISC-V, and all 17 smoke groups pass on it, under HVF and under TCG.
- `toolchain/arch.sh`, which every build script sources, turns `VOS_ARCH` into the target triple, the ISA flags, the sysroot, the output directory, the Linux name of the architecture, and the LLVM back end. RISC-V keeps `build/` and `sysroot/`; other architectures use `build/<arch>/`, with build trees in `build/third_party` suffixed by architecture.
  - BusyBox and Vim build in their source trees, so AArch64 unpacks its own copies.
  - CMake builds take `toolchain/vos-aarch64.cmake`, whose compilers are `vos-cc-aarch64` and `vos-cxx-aarch64`: `vos-cc` and `vos-cxx` with the architecture fixed, since ninja runs them without the build script's environment.
  - `install_linux_headers.py` takes the architecture, for the `asm` headers and the system call ABIs (`renameat` on arm64).
- Built for AArch64: musl (static and shared, the shared one as `/lib/ld-musl-aarch64.so.1`), libc++, compiler-rt, BusyBox, ncurses, bash, PCRE2, fish, Vim, make, libevent, tmux, htop, strace, gdb and gdbserver, LLVM's libraries, llc, lld, clang, `libvlangrt`, the native `vlangc`, and every vLang program. The host `vlangc` takes `--target aarch64-unknown-linux-musl`; on vOS it runs `/bin/llc` and `/bin/ld.lld`, which vLang now does on AArch64 too.
- Two fixes to `vos-cc` for both architectures: `-r` (a partial link, which BusyBox's build uses) no longer adds the start files and libc, and the compiler's own headers (`arm_neon.h` and the like) come after musl's, since `-nostdinc` drops them.
- The raw system call header `user/include/vos_syscall.h` and `vsh` work on both.
- `tests/smoke.py` boots the QEMU of `VOS_ARCH` (`make ARCH=aarch64 test` passes it), under HVF on Apple Silicon unless `VOS_ACCEL` says otherwise. No test needed an architecture-specific check beyond the triple and `uname -m`.
- The C-only bring-up image of Step 2 stays as `make bringup` (`build/<arch>/disk-bringup.img`), for the next architecture.
- Smoke times for three groups running side by side, on an M-series host with the other load closed: the `clang` group (C and C++ compiled and run on vOS) takes 6.2 s on AArch64 under HVF, 26.9 s on AArch64 under TCG, and 43.7 s on RISC-V; `toolchain` (vlangc, llc, and lld on vOS) 3.5 s, 12.2 s, and 18.5 s.
- Building the AArch64 userland from scratch takes about an hour on an 8-core host, most of it LLVM and clang.

**Step 4: tests and speed (done).** The smoke suite and `make run` on both architectures came with Steps 2 and 3.
- The clang++ measurement of Section 7, repeated on AArch64 under HVF (2026-12-24): `clang++ --version` 0.15 s, preprocessing 0.26 s (68,760 lines), a full compile 0.6–0.8 s at `-O0` and 0.64 s at `-O2`, and linking 0.14 s, about 30 times faster than RISC-V under TCG.
- `toolchain/build_llvm_tree.sh` builds llc, lld, clang, and the LLVM libraries the native vlangc links in one build tree per architecture (`build/third_party/llvm-<arch>-clang-build`), replacing `build_llvm_target.sh`, `build_llc_lld_target.sh`, and `build_clang_target.sh`, which compiled LLVM's libraries twice. The Makefile runs it once, for `$(BUILD_DIR)/llvm-tree.stamp`. The old `llvm-<arch>-build` trees are no longer used.
- A race in the PL011 driver, found by running the login groups 24 times in parallel: after draining the receive FIFO, `uart_rx_irq()` cleared the receive interrupts through `UARTICR`, which also cleared the interrupt of a character that arrived in between. That character then waited with no interrupt, QEMU stopped delivering input behind it, and the console stopped mid-word (2 of 24 runs). The receive interrupts clear themselves when the FIFO is read empty, so the driver now only changes the mask.
- `/etc/issue` says `vOS on \m.`, and init expands getty's `\s`, `\n`, `\r`, and `\m`, so the banner names the machine it runs on.

**Later:** a Raspberry Pi 4/5 or other real board (needs its own interrupt controller, UART, SD/eMMC or NVMe, and Ethernet drivers), and `x86_64`, which the architecture layer makes possible but nothing asks for.

### Phase 20: Graphics (Done; the desktop goes on in Phase 23)

A windowed desktop for vOS, with the window server written in vLang. QEMU on the host already offers `virtio-gpu-device`, `virtio-keyboard-device`, `virtio-mouse-device`, and `virtio-tablet-device` on the RISC-V `virt` machine, all VirtIO-MMIO like the existing block and network drivers. Most of the IPC a display server needs is in place: Unix sockets that pass descriptors (`SCM_RIGHTS`), `MAP_SHARED`, `poll`, `timerfd`, `signalfd`, and `eventfd`. `epoll` comes from Phase 18.

**Step 1: kernel drivers.**
- A VirtIO-GPU driver in 2D mode: resources backed by guest pages, `TRANSFER_TO_HOST_2D` and `RESOURCE_FLUSH`, the cursor queue, and display-size change events. No 3D (virgl) yet.
- `/dev/fb0` with the Linux fbdev ioctls (`FBIOGET_VSCREENINFO`, `FBIOGET_FSCREENINFO`, `FBIOPAN_DISPLAY`) and `mmap`, so existing fbdev software runs. A minimal DRM/KMS interface (dumb buffers, one CRTC, page flips with vblank events) follows once a client needs double buffering without tearing.
- A VirtIO input driver exposing `/dev/input/event*` in the Linux evdev format (`struct input_event`, `EVIOCGNAME`, `EVIOCGBIT`, `EVIOCGRAB`), with absolute pointer events from the tablet so the host cursor maps one to one.
- `memfd_create` with sealing (`F_ADD_SEALS`, `F_GET_SEALS`), so clients can share buffers that the server can trust not to shrink.
- `make run-gui` starts QEMU with a display (`-device virtio-gpu-device -device virtio-keyboard-device -device virtio-tablet-device`); `make run` stays on the serial console. Tests take screenshots through the QEMU monitor (`screendump`) and compare known pixels.

**Step 1, as built.**
- `kernel/drivers/virtio_mmio.c` is a VirtIO-MMIO transport that the new drivers share: probing, feature negotiation (legacy and modern), split virtqueues, and interrupt routing by slot. The block and network drivers keep their own code for now.
- `virtio_gpu.c` drives the GPU in 2D mode. The framebuffer is one contiguous guest allocation sized for 1920x1200, the backing of a B8G8R8X8 host resource at the size the display reports (QEMU's default is 1280x800). `/dev/fb0` (major 29, group `video`) answers `FBIOGET_VSCREENINFO`, `FBIOPUT_VSCREENINFO` (a size up to 1920x1200), `FBIOGET_FSCREENINFO`, `FBIOPAN_DISPLAY`, `FBIO_WAITFORVSYNC`, and `FBIOBLANK`, maps its pages with `mmap`, and supports `read`, `write`, `pread`, and `lseek`. The driver has no interrupts. The timer tick reaps completions and, while anyone has `/dev/fb0` open or mapped, queues `TRANSFER_TO_HOST_2D` and `RESOURCE_FLUSH` for the whole screen about 30 times a second. `FBIOPAN_DISPLAY` pushes a frame at once and waits for the host. vOS additions in `user/include/vos_fb.h`: a 64x64 hardware cursor on the cursor queue (`VOSFB_CURSOR_IMAGE`, `VOSFB_CURSOR_MOVE`), and `VOSFB_DISPLAY_SIZE` for the size the host asks for after a display event, which `poll` reports as `POLLPRI`.
- `virtio_input.c` exposes each keyboard, mouse, or tablet as `/dev/input/eventN` (major 13, minor 64 + N, group `input`). Events are Linux `struct input_event` stamped with `CLOCK_REALTIME`, in a 512-event queue that reports `SYN_DROPPED` on overflow. The device answers `EVIOCGVERSION`, `EVIOCGID`, `EVIOCGNAME`, `EVIOCGPHYS`, `EVIOCGPROP`, `EVIOCGKEY`, `EVIOCGBIT`, `EVIOCGABS`, `EVIOCGRAB`, and `EVIOCSCLOCKID`. All readers share one queue, so the grab is implied: the display server is meant to be the only reader.
- `memfd_create` makes a tmpfs file that `/proc/PID/fd` shows as `/memfd:NAME (deleted)`. `fcntl` adds and reads seals (`F_SEAL_SEAL`, `SHRINK`, `GROW`, `WRITE`, `FUTURE_WRITE`). `F_SEAL_WRITE` waits for shared writable mappings to go (`EBUSY` until then). Sealed files refuse `write`, `ftruncate`, and shared writable `mmap`, and `mprotect` cannot make a read-only shared mapping writable. Private mappings stay copy-on-write.
- The `vos` user is in the new `video` (44) and `input` (105) groups.
- `make run-gui` opens a QEMU window. The `gui` smoke group boots with the GPU, a keyboard, a tablet, and a QMP socket. `fbtest draw` paints four quadrants through `mmap`, and the test reads them back with QMP `screendump`. `fbtest input` reads the key and pointer events that QMP `input-send-event` injects, and `mm_test memfd` checks the seals.

**Step 2: a framebuffer milestone.** A C test program draws to `/dev/fb0` and echoes evdev input, then SDL2's fbdev or kmsdrm backend and one SDL example run full screen. This proves the drivers before any window server exists.

**Step 2, as built.**
- SDL2 has no fbdev backend, and KMSDRM needs libdrm, GBM, and EGL, so vOS has its own: `toolchain/sdl/SDL_vosfbvideo.c`, the `vosfb` video driver. It reports one display at the framebuffer's size. Every window sits at the origin with mouse and keyboard focus, and a window surface is a shadow buffer that `SDL_UpdateWindowSurface` copies to the mapped `/dev/fb0` before `FBIOPAN_DISPLAY`. Input goes through SDL's own evdev layer (keymaps, text input, and the tablet scaled to the display). Without udev, that layer left device discovery as a TODO; a patch scans `/dev/input/event*` and classifies each device by its capabilities.
- `toolchain/build_sdl.sh` fetches SDL2 2.32.10 (7.6 MB, SHA-256 pinned), patches the driver in, and builds it with CMake as static `libSDL2.a`, `libSDL2main.a`, and `libSDL2_test.a` in the sysroot. Everything that needs X11, Wayland, OpenGL, udev, D-Bus, or a sound server is off; audio has only the dummy and disk drivers. The headers and libraries are also on the disk, so `cc -I/usr/include/SDL2 prog.c -lSDL2 -lm` builds SDL programs on vOS itself.
- On the disk: SDL's `testsprite2` and `testdraw2` examples (`/usr/lib/sdl2-examples`, linked from `/usr/bin`) and `sdl_demo` (`user/apps/sdl_demo.c`), which bounces squares full screen and echoes key, text, and pointer events.
- The `gui` smoke group runs `sdl_demo` and checks the screen through `screendump`. It injects a key and pointer motion for SDL, runs `testsprite2` for seven seconds, and compiles an SDL program on the device.

**Step 3: the window server, in vLang.**
- One process owns the display and input devices. Clients connect over a Unix socket (`/run/vos-display`), and the protocol follows Wayland's model so a compatibility layer stays possible: objects with ids, requests and events, buffers shared as memfds with descriptors passed over the socket, damage rectangles, and frame callbacks.
- The server composites windows with damage tracking, draws decorations, and handles focus, stacking, moving, resizing, and a cursor. It routes keyboard input with a keymap (US first, then a layout file) and pointer input to the window under the cursor.
- A client library in vLang (and a C header for ported programs).
- vLang will need what this asks for, such as byte buffers, structs laid out for `mmap`, and descriptor passing in the `os` module. Language changes go through a proposal first.

**Step 3, as built.** [display-protocol.md](display-protocol.md) describes the protocol.
- **The server.** `vdisplay` (`user/display/vdisplay.vl`, about 1,100 lines of vLang, at `/usr/bin/vdisplay`) is one process driven by one `epoll` loop.
  - It listens on `/run/vos-display`, a tmpfs that the kernel now mounts at boot.
  - Messages are `SOCK_SEQPACKET` packets: an 8-byte header of object id, opcode, and size, then little-endian arguments.
  - Clients share XRGB8888 buffers as memfds sealed against shrinking.
  - A commit copies the damaged part of a buffer into the server's copy of the window and releases the buffer at once.
  - At most about 60 times a second, a one-shot `timerfd` triggers a render: damaged screen rectangles are composited into a back buffer, copied to the mapped `/dev/fb0`, and shown with `FBIOPAN_DISPLAY`. Frame callbacks finish after that.
  - Windows get title bars drawn with an 8x8 bitmap font: the public-domain VGA font from SDL's test library, in `font.vl`. They also get borders, a close box, and a resize grip.
  - The pointer is the GPU's hardware cursor.
  - Window management: click to focus and raise, drag to move or resize (the client gets `CONFIGURE` and commits the new size), Alt+Tab, and Alt+F4.
  - Keyboard input goes through a layout file (`/usr/share/vos/keymaps/us.map`, lines of `code normal shifted`), with Shift, Caps Lock, Ctrl, and Alt.
  - Pointer input goes to the window under the cursor, with an implicit grab while a button is down.
  - Display size changes from the host arrive as `POLLPRI`, and the server switches the framebuffer with `FBIOPUT_VSCREENINFO`.
- **Client libraries.** `user/display/display.vl` for vLang has `connect()`, `Connection.create_window`, `events(timeout)`, a `Window` whose `pixels()` is a canvas, `damage_rect`, and `present()`. For C, `<vos_display.h>` and `libvosdisplay.a` are in the sysroot and on the disk, so `cc prog.c -lvosdisplay` works on vOS too.
- **Demos.** `wsdemo` (vLang) and `wshello` (C), in `/usr/vos/bin`, draw animated windows and print the events they get. In QEMU, a client that redraws on each frame callback runs at about 57 frames a second, and compositing a full screen takes about 0.2 ms under HVF.
- **What vLang gained.** The server needed `addr_of`, span `fill`/`copy_from` and little-endian accessors, and the `sys` module. `sys` provides descriptors, `ioctl`, `mmap` with a `Mapping` that unmaps itself, `poll` and `epoll`, `eventfd`, `timerfd`, `memfd` and seals, Unix sockets, and `send_fds`/`recv_fds`.
- **Tests.** The `gui` smoke group starts `vdisplay` and runs `wsdemo`. It checks the window on the screen, a click and a key, a move, a resize, and the close box. It then runs `wshello`, and compiles and runs a C client on the device.
- **Known issue.** QEMU's `screendump` sometimes returns a frame from up to a few seconds earlier, even though the guest framebuffer, read through both `read` and `mmap`, already holds the new one. The screen checks therefore poll for up to 5 seconds.
- **Left for later.**
  - Several buffers per window, so a client can avoid the copy.
  - Clipboard and drag and drop.
  - Cursor shapes chosen by clients.
  - Key repeat.
  - Starting the server at boot.

**Step 4: programs.**
- Text: FreeType with a bundled open-licence font (bitmap fonts first if FreeType waits), and a font cache in the client library.
- A graphical terminal emulator (in vLang) on a pty, so fish, Vim, htop, and tmux run in windows.
- An SDL2 backend for the window server, which brings ported SDL programs and games (done: the `vosdisplay` driver).
- A launcher or panel, an image viewer, and a clock as small vLang examples (done: `vshell`, `vview`, and `vclock`).

**Step 4, as built so far.**
- **Text (A1, done).** `user/lib/vd_text.c` in `libvosdisplay.a` is the text engine for both client libraries:
  - UTF-8 decoding;
  - a glyph cache per font (open addressing, keyed by code point);
  - coverage blended into 0x00RRGGBB canvases, clipped, with `?` for missing characters.
  - **Fonts.** There are two kinds. The first is the built-in 8x8 font at any integer scale. The second is TrueType or OpenType files through FreeType 2.13.3, anti-aliased with light hinting; that code is in `vd_font_file.c`, so only programs that open font files link `-lharfbuzz -lfreetype -lm`. Since Phase 33, HarfBuzz shapes the text, and characters a font lacks fall back to the Chinese font (MiSans or HarmonyOS Sans SC in the weight nearest the face's, or LXGW Neo XiHei, by the `chinese_font` setting) and then DejaVu Sans. The interface is set in MiSans, Latin and Chinese (with another `chinese_font`, its Chinese comes from that font), and terminals in Noto Sans Mono or Inconsolata ([design/lucid.md](design/lucid.md)).
  - **Build and disk.** `toolchain/build_freetype.sh` builds FreeType without zlib, bzip2, libpng, Brotli, or HarfBuzz; the archive is 2.6 MB, SHA-256 pinned. It also unpacks DejaVu Sans, Sans Mono, and their bold faces from the 5.4 MB DejaVu 2.37 archive, also pinned. The fonts go into `/usr/share/fonts/dejavu`. The disk also gets `libfreetype.a` and its headers.
  - **Bindings and checks.** The vLang module `user/display/text.vl` wraps the engine through `extern "C"`, and `toolchain/vlang-vos` now passes link arguments such as `-lvosdisplay` through. `wsdemo` labels its frames in DejaVu Sans and `wshello` in the built-in font. The `gui` smoke group checks the label on screen, and a C program compiled on vOS opens DejaVu Sans and measures text with both fonts.
- **Terminal (A2, first round).** `vterm` (`user/display/vterm.vl`, `/usr/bin/vterm`) is a terminal emulator in vLang.
  - **Model.** `term.vl` follows xterm closely enough for `TERM=xterm-256color`, which ncurses has built in:
    - cursor movement, erasing, insert and delete of characters and lines, and scroll regions;
    - SGR with 16, 256, and 24-bit colours, plus bold, dim, underline, reverse, and strike;
    - the alternate screen, DEC line drawing, double-width characters, tab stops, and OSC titles;
    - bracketed-paste and mouse modes;
    - replies to device-attribute and cursor-position queries.
  - **Window.** `vterm.vl` runs the user's shell, or `-e COMMAND`, on a pseudo-terminal through `vd_pty_spawn()`, a new helper in the C library.
    - Cells are drawn in DejaVu Sans Mono (bold for bold), with box-drawing lines and full blocks drawn to fill their cells.
    - Keys become xterm sequences: cursor and function keys with modifiers, application cursor mode, and Alt as an Esc prefix. They repeat while held.
    - Resizing the window resizes the terminal (`TIOCSWINSZ`, so the program gets `SIGWINCH`).
  - **Scrollback, selection, and the mouse** (third round):
    - **Scrollback.** The main screen keeps 2000 rows. The wheel, Shift+PgUp, and Shift+PgDn scroll the view, and a bar in the right margin shows where it is. A key that goes to the program returns to the live screen; new output keeps the view where it is.
    - **Selection.** Dragging selects, a double click takes a word, a triple click takes a line, and dragging past an edge scrolls. Releasing the button copies the text. Rows that autowrap are marked, so a long line copies as one line.
    - **Paste.** The middle button, Shift+Insert, and Ctrl+Shift+V paste (Ctrl+Shift+C copies again). Text is wrapped in the bracketed-paste markers when the program asked for them.
    - **Clipboard.** The window server now keeps one clipboard of text for all its clients (`SET_CLIPBOARD` and `GET_CLIPBOARD`; the text travels in memfds).
    - **Mouse reporting.** Programs that ask for the mouse get its events: clicks (mode 1000), drags (1002), and all motion (1003), in the original encoding or SGR (1006), with modifiers. Shift keeps the mouse for selecting. On the alternate screen, the wheel sends cursor keys to programs that did not ask for the mouse.
  - **Status.** fish, Vim, htop, and tmux (splits included) run in it, and Vim with `mouse=a` takes clicks. The `gui` smoke group checks:
    - a red block printed through the pty;
    - keys typed into vterm reaching its program;
    - htop drawing in colour;
    - scrollback, selection, and paste, by double-clicking a number that is only in the scrollback and pasting it back into the program.
  - **Fixes found through vterm.**
    - ncurses is built without extended colours, so it keeps numbers in shorts. The generated fallback entries for the 256-colour terminals said `pairs#65536`, which wrapped to 0: `has_colors()` still answered yes, but no colour pair could be set, and htop drew in monochrome. `build_bash.sh` now clamps the value to 32767, as `tic` does, and `build_tools.sh` relinks htop and tmux whenever `libncurses.a` changes.
    - The text engine blended red and blue packed into one word, so red's remainder leaked into blue and glyph edges had blue fringes. It now blends each channel separately.
- **SDL in windows (A3).** `toolchain/sdl/SDL_vosdisplayvideo.c` is a second vOS video driver for SDL2, `vosdisplay`. It opens each SDL window as a window on the window server, through the C client library.
  - **Choosing a driver.** SDL tries `vosdisplay` first and falls back to `vosfb` (the whole framebuffer) when no window server answers. `SDL_VIDEODRIVER` picks one.
  - **Windows.** Window titles and sizes follow SDL's calls. A window SDL may resize takes the size the user drags it to; one it may not resize keeps its size. Fullscreen becomes a window as large as the screen.
  - **Input.** The server's key, text, pointer, button, wheel, focus, and close events become SDL events. Keys map through SDL's Linux scancode table, and characters become text input unless Ctrl or Alt is held.
  - **Drawing.** The window surface is the window's canvas. `SDL_UpdateWindowSurface` presents it, then waits (up to 100 ms) until the server has taken the frame. This paces programs that draw as fast as they can: `testsprite2` runs at about 58 frames a second instead of spinning at over 7000. The C library gained `vd_busy()` for this.
  - **Linking.** `libSDL2.a` carries the client library's connection code, so programs still link with `-lSDL2` alone, on the host and on vOS.
  - **Status.** `sdl_demo --window WxH` opens a window instead of filling the screen. The `gui` smoke group runs it on the window server, moves the pointer into its window, and presses a key; SDL must report the vosdisplay driver and the pointer in window coordinates. `testsprite2 --info video` must report the vosdisplay driver too.

- **The desktop (A4).** The desktop takes after macOS, in original artwork.
  - **The window server.**
    - Windows have a light title bar with close, minimize, and zoom buttons on the left and a centred title, rounded corners, a hairline edge, and a soft shadow. The wallpaper is a dusk gradient.
    - Any edge or corner resizes a window, and a double click on the title zooms it.
    - The server repeats held keys, and clients choose the pointer's shape over their windows.
    - Buffers may have premultiplied alpha.
  - **The shell.** Two window roles, a menu bar and a Dock, have no frame and stay above other windows. Normal windows keep to the area between them. Clients that watch the window list get every program's windows, and can show and restore them.
  - **`vshell`** draws a translucent menu bar and a floating Dock.
    - The menu bar shows the vOS mark, the program that has the keyboard, and the date and time.
    - The Dock holds the programs in `/etc/vos/dock.conf`, then any other program with a window. A dot marks the running ones. A click starts a program or shows its window.
    - `user/display/paint.vl` has the anti-aliased drawing that `vshell`, `vclock`, and `vview` share.
  - **`vclock`** is an analog clock. **`vview`** shows binary PPM and uncompressed BMP images, scaled to fit, or a sample picture.
  - **Starting the desktop.** `/etc/rc` runs `desktop start` (the window server and `vshell`) when `/dev/fb0` exists, unless `/etc/vos/no-desktop` does. `desktop stop` ends it. The desktop runs as root, so programs started from the Dock do too.
  - **Display size.** `make run-gui` on macOS scales the picture with the QEMU window. The desktop never shrinks below the 1280x800 it starts at, and full screen makes it larger.
  - **Status.** The `gui` smoke group checks:
    - the desktop started at boot;
    - starting the clock from the Dock;
    - minimizing it with the yellow button;
    - restoring it from the Dock.

**Later:** a Wayland compatibility layer (libwayland and the core protocols translated to the native ones) for GTK and Qt, virgl 3D acceleration with Mesa, multiple displays, input methods, and the display on real hardware once Phase 19 or a RISC-V board brings native drivers.

### Phase 21: Vitra, a 3D Graphics Engine (Done — Steps 1–4)

**Vitra** (Latin for panes of glass) is vOS's own rendering API, in the role OpenGL plays elsewhere: applications describe geometry, textures, and shaders, and Vitra draws them into a window of the Phase 20 window server. It is a library first (`libvitra`, with a C header `vitra.h`, a vLang module `vitra`, and the `.vsl` shader compiler `vslc`; C names use the `vitra_` prefix).

**Step 1: the API and a software rasterizer (Done — Phase 23 Track V).**
- Explicit API: device, swap chain bound to a window surface or `/dev/fb0` or offscreen target, buffers, textures, samplers, pipeline objects, command lists, fences, and async submission.
- Tile-based software rasterizer: 64×64 tiles on all harts, 28.4 fixed-point top-left fill rule, 8×8 block reject/accept with edge-free row-span fast path, early bin flush (>32K tris/pass), perspective-correct interpolation, depth & front/back stencil, 12-factor/5-op blending, mipmapped bilinear/trilinear sampling, and per-sample 4× MSAA.

**Step 2: shaders (Done — `.vsl` + `vslc` + `dlopen`).**
- Vitra Shader Language (`.vsl`, [vsl.md](vsl.md)) with `vec2`/`vec3`/`vec4`/`mat4`, `uniform`, `texture`, `in`, `varying`, `@vertex`/`@fragment`, swizzles, math/sampling built-ins, and `discard;`.
- `/usr/bin/vslc` compiles `.vsl` to vectorized-friendly self-contained C11 matching Vitra's 2×2 quad SoA ABI (both AOT `--prefix` and runtime `--shared` via `vitra_shader_compile()` calling `/usr/bin/vslc` + `/usr/bin/clang -shared -fPIC` + `dlopen()`), avoiding an LLVM ORC JIT dependency in the sysroot.
- Editor tooling: `vsl.vim` syntax/ftdetect/indent plugin installed in Vim 9.1 and `.vsl` support in `vlangc lsp`.

**Step 3: tools and examples (Done).**
- `vitra.vl` provides `Vec2`/`Vec3`/`Vec4`/`Mat4` value types with operator overloads (`cube.vl` upgraded).
- `/usr/bin/vitra_cube`, `/usr/bin/vitra_cube_vl`, and `/usr/bin/vitra_obj` (Wavefront `.obj` + glTF 2.0 `.glb` loader, Vitra glyph-atlas HUD overlay; ships `/usr/share/vitra/models/knot.{obj,glb}` and `/usr/share/vitra/shaders/phong.vsl`).
- `vitra_test` (35 unit/reference tests including `check_image_tol` ±2/channel ≤0.1% with PPM diff and `vsl_aot`) plus dynamic `vitra_vsl_test` (runtime `.vsl` compilation + `dlopen`).

**Step 4: GPU back end — VirtIO-GPU 3D / Virgl (Done).**
- Kernel driver (`kernel/drivers/virtio_gpu_3d.c`, `user/include/vos_gpu.h`, minimal Virgl feature/ctrlq hook in `kernel/drivers/virtio_gpu.c`) exposes `/dev/vosgpu` with per-`open` contexts, 3D resource backing & `mmap`, `TRANSFER_{TO,FROM}_HOST_3D`, `SUBMIT_3D`, and fence waits. Tested directly by `/usr/vos/bin/gpu3d_test`.
- `vslc` emits `VERT` / `FRAG` TGSI strings (`user/vitra/vslc/tgsi_emit.inc`) alongside C11 shaders, registered via `__attribute__((constructor))` (AOT) or exported symbols (`--shared`). Unsupported constructs emit `NULL` for seamless C11 fallback.
- Vitra Virgl backend (`user/vitra/src/virgl.c`, `virgl_proto.h`) automatically accelerates passes whose pipelines carry TGSI IR when `/dev/vosgpu` is present (unless `VITRA_BACKEND=sw`), supporting clear, `phong.vsl`/`tunnel.vsl`, uniforms, textures, samplers, blending, depth/stencil (`D32F`/`D24S8`), and 4× MSAA resolve via `VIRGL_CCMD_BLIT`.
- `Makefile` adds `GPU_3D=1` (`virtio-gpu-gl-device`, `-display sdl,gl=on` on Linux), and `tests/smoke.py` adds the opt-in `vitra-gpu` group (`gpu3d_test`, `vitra_gpu_test`, `vitra_tunnel --seconds 1`). On 2D-only QEMU without `/dev/vosgpu`, Vitra falls back seamlessly to software rendering.
- **Measured `tunnel.vsl` 640×480 (WSLg, `-display sdl,gl=on`):** AArch64 `16.66 ms/frame` vs `115.96 ms/frame` (**6.96×**); RISC-V `17.57 ms/frame` vs `183.24 ms/frame` (**10.43×**).

**Later:** an OpenGL ES 2.0/3.0 compatibility layer on Vitra, then compute shaders.


### Phase 22: Conformance, Services, and Speed (Done)

Conformance, system services, native compiler performance, and additional first-party vLang utilities, taking over items 2 and 4 of the Next Horizons below.

**Step 1: conformance (Done).** musl `libc-test` (`63e36e9`, functional + regression suites: 134 standalone static tests) and the Open POSIX Test Suite (`1.5.2`, 370 dynamically linked core kernel/POSIX tests across signals, timers, mmap, mqueue, semaphores, and pthreads) are built for vOS (`toolchain/build_libc_test.sh`, `toolchain/build_posix_test.sh`) and run on both architectures.
- **musl `libc-test` (2026-12-25):**
  - Baseline: RISC-V **120 / 134 (89.6%)**, AArch64 **121 / 134 (90.3%)**.
  - Round 2 (`RLIMIT_DATA` / `RLIMIT_AS` enforcement in `vma.c`/`prlimit64`, `find_gap` fallback below `mmap_base`, `-fno-builtin -frounding-math`): RISC-V **124 / 134 (92.5%)**, AArch64 **125 / 134 (93.3%)**.
  - Round 3 (`SYS_set_robust_list` / `SYS_get_robust_list` + `exit_robust_list`, `FUTEX_LOCK_PI` / `FUTEX_TRYLOCK_PI` / `FUTEX_UNLOCK_PI`): RISC-V **128 / 134 (95.5%)**, AArch64 **128 / 134 (95.5%)** — all kernel-side failures resolved (`pthread_robust`, `pthread-robust-detach`, `pthread_mutex_pi`, `raise-race` all pass; remaining 6 failures are upstream musl 1.2.5 behavior: `mntent`, `strptime %F`, `strtold`, `wordexp`, `regex-backref-oob`, `regexec-backref`).
- **Open POSIX Test Suite 1.5.2 (2026-12-25):**
  - Baseline (3s timeout, before status 4/5 separation): RISC-V **296 / 370 (80.0%)**, AArch64 **297 / 370 (80.3%)**.
  - Round 4 (`mm_mmap` rejecting `MAP_SHARED | MAP_PRIVATE` with `EINVAL` and checking file `offset + len` `EOVERFLOW`, proper `PTS_UNSUPPORTED`/`PTS_UNTESTED` separation, 6s timer timeout): RISC-V **318 / 356 (89.3%)**, AArch64 **319 / 356 (89.6%)** (14 unsupported/untested; `mq_open`/`mq_send` 0 failures; remaining failures are mainly `mmap` edge cases [8], `timer_settime`/`timer_create` [9], `pthread_rwlock` priority/writer-preference tests [8], and `fork` [4]).

**Step 2: names and terminals (Done).**
- DHCP (`udhcpc`) writes received DNS servers and search domains atomically into `/etc/resolv.conf`, alongside `/etc/hosts` (`localhost`, `vos`). `/usr/vos/bin/dns_test` verifies `/etc/resolv.conf`, `/etc/hosts`, `AI_NUMERICHOST`, and live UDP DNS resolution through musl's `getaddrinfo` stub resolver.
- A curated ABI-5 terminfo database (`toolchain/build_terminfo.sh`, 26 terminal descriptions) is installed at `/usr/share/terminfo`, and ncurses is configured with `--with-default-terminfo-dir=/usr/share/terminfo --with-terminfo-dirs=/usr/share/terminfo:/etc/terminfo`. `dns_test` verifies loading non-fallback `TERM` entries (`alacritty`, `rxvt-256color`, `foot`) with 256 colours.

**Step 3: remote access and privilege (Done).**
- Dropbear 2024.86 (`toolchain/build_dropbear.sh`, multi-call static binary: `dropbear`, `dbclient`/`ssh`, `dropbearkey`, `scp`). `/etc/rc` generates `/etc/dropbear/dropbear_ed25519_host_key` on first boot and starts `dropbear -p 22`; `make run` forwards `127.0.0.1:2222` to port 22 (`SSH_PORT=2222`). Covered by the `ssh` smoke group (loopback `ssh` as `root` and `vos`, `scp`, forwarded banner check, and host-key persistence across reboot).
- OpenDoas 6.8.2 (`toolchain/build_doas.sh`, setuid `/usr/bin/doas`, `/etc/doas.conf` permitting `:users` as root and `nopass root`). Covered by the `users` smoke group.

**Step 4: faster native compiling (Done).**
- **LRU page cache + cached `vfs_pread` (`kernel/fs/vfs.c`):** switched page cache eviction from LIFO to LRU (`last_used` / `cache_clock`) and routed regular disk reads (`DEV_DISK && VNODE_FILE`) through `cache_load()`, keeping hot `clang` pages and libc++ headers in RAM across runs.
- **Precompiled libc++ headers (`toolchain/vos_std.hpp`, `toolchain/build_libcxx_pch.sh`):** relocatable PCHs (`/usr/include/c++/v1/vos_std.hpp.pch` for `-O0` and `vos_std.O2.hpp.pch` for `-O2`, ~15–16 MiB each) built with the matching LLVM 19.1.7 host frontend and `-fpch-validate-input-files-content` enabled in `clang++.cfg`/`c++.cfg`. Documented in `README.md` and covered in the `clang` smoke group.
- **Native `clang`, `llc`, and `ld.lld` at `-O2` + ThinLTO + `mimalloc` (`toolchain/build_mimalloc.sh`, `toolchain/build_llvm_tree.sh`):** switched the LLVM cross-build from `MinSizeRel` to `-O2` with `-DLLVM_ENABLE_LTO=Thin` and linked `mimalloc` 2.1.7 (`mimalloc.o`, 64 MiB arena reserve for 512 MiB guests) as the allocator (`clang` binary: 66 MiB RISC-V, 77 MiB AArch64; disk image: 320 / 346 of 512 MiB).
- **Before / after timings** (`<iostream>` + `<vector>` + `<string>`, 80,431 preprocessed lines, Apple Silicon host, 2026-12-25):

  | Benchmark | RISC-V before (Sec. 7) | RISC-V after (warm) | AArch64 before (HVF) | AArch64 after (warm) |
  |---|---:|---:|---:|---:|
  | `clang++ --version` | 1.5 s | **0.12 s** (0.45 s cold) | 0.21 s (cold) | **0.00 s** (0.17 s cold) |
  | Preprocess (`-E`) | 8.3 s | **1.64 s** (1.97 s cold) | 0.26–0.38 s | **0.10 s** (0.28 s cold) |
  | Compile + link (`-O0`, no PCH) | 20.6 s | **10.59 s** | 0.8–1.06 s | **0.72 s** |
  | Compile + link (`-O2`, no PCH) | 20.8 s | **10.08 s** | 0.6–0.79 s | **0.43 s** |
  | Compile + link (`-O0`, `-include-pch`) | — | **2.79 s** (3.04 s cold) | — | **0.12 s** (0.24 s cold) |
  | Compile + link (`-O2`, `-include-pch`) | — | **3.13 s** (3.31 s cold) | — | **0.13 s** (0.26 s cold) |
  | Link only (`.o` → ELF) | 1.0 s | **0.27 s** | — | **0.01 s** |

**Step 5: more vLang commands (Done).** First-party vLang implementations of `mv`, `rm`, `ln`, `du`, `df`, and `grep` (`user/apps/*.vl`) replace their BusyBox applets in `/bin`, alongside the existing `cat`, `head`, `ls`, `mkdir`, `tail`, `tee`, `tree`, `uniq`, and `wc`. `mv` falls back to recursive copy+remove across filesystems (`EXDEV`), `rm` refuses `/`/`.`/`..` and unlinks symlinks without descending into target directories, `ln` supports hard/symbolic links with `-f`/`-n`, `du` supports `-abchks` and `-d`, `df` reports `/proc/mounts` via `statvfs` (`-hkPi`), and `grep` uses musl `regcomp`/`regexec` for POSIX BRE/ERE (`-E`) plus `-F`/`-i`/`-v`/`-n`/`-c`/`-q`/`-l`/`-h`/`-H`/`-o`/`-w`/`-x`/`-e`. Covered in the `bash` and full dual-arch smoke suites.

### Phase 23: Four Tracks at Once

Phase 23 runs four tracks in parallel in the same checkout, two of them written by Claude and two by Gemini, with the split and the messages between them in `docs/work-split.md` (local, untracked):

- **Track C (Claude): the desktop.** The look and the feel of the Phase 20 desktop, plus menus, the login screen, and sessions. Done; the section below.
- **Track G (Gemini): the desktop's services.** Damage rectangles and the `vprof` profiler (G2), Inter and JetBrains Mono with gamma-correct blending (G3), the timezone database, `desktop.conf`, `vsettings`, and wallpapers (G4), the `vfiles` file manager (G5), and the `vsession` session daemon (G1).
- **Track H (Gemini): SIMD, sound, and two programs.** H1 below, the VirtIO sound driver with `/dev/dsp` and `vplay` (H2), and `vprefs` and `vedit` (H3).
- **Track V: Vitra**, the renderer of Phase 21, brought forward. The section after next.

### Phase 23 — Track C: The Desktop (Done)

The desktop of Phase 20 step 4, made to feel finished. All of it is in `user/display/` (vLang) and `user/lib/` (the C client library), in original artwork.

- **C1: continuous corners and an even Dock.** Every rounded rectangle — window frames, the Dock, its icons, and the shapes `paint.vl` draws — turns its corners on a quarter superellipse (`|x|^3 + |y|^3 = 1`) instead of a circular arc. An arc meeting a straight edge jumps in curvature (G1 continuity); the superellipse meets it with matching curvature (G2), as macOS's corners do. The curve reaches 24 pixels along each edge on window frames and twice the radius in `paint.vl`, and `vdisplay` builds its corner table from 4x4 samples per pixel. The Dock has the same padding on all four sides of its icons, with the running dots centred in the padding below.
- **C2: a compositor that busy programs cannot delay.** `vdisplay` composes a frame starting at the topmost opaque window that covers the region, skipping the wallpaper and everything under it: with two animated SDL programs overlapping, a frame went from about 3.0 ms to 1.9 ms. The server runs at `SCHED_RR` priority 10 (`vd_realtime()`, since musl's `sched_setscheduler` always fails), and the kernel now takes a hart from a less important thread the moment a real-time thread wakes with no hart idle. `vdisplay --stats` prints the frame rate and the time spent composing, copying, and flushing every two seconds.
- **C3: HiDPI.** `vdisplay` draws at a scale in screen pixels per point: 2 on screens of at least 2560x1600, else 1, or what `--scale` or `desktop.conf` says. Title bars, buttons, corners, shadows, resize bands, and the cursor all double, and fonts open at twice the size. Clients learn the scale from `WELCOME` and `SCREEN`; one that answers with `WINDOW_SET_SCALE` is shown pixel for pixel, and any other buffer (an SDL program's, say) is enlarged by whole pixels, so it keeps its size in points. `vshell`, `vclock`, `vterm`, `vview`, and `vfiles` all draw pixel for pixel.
- **C4: menus and frosted glass.** A fourth window role, the menu, is a pop-up placed over everything; while menus are open, a press elsewhere or Escape closes them and goes no further. `WINDOW_SET_MENUS` gives a program's menus, watchers see them as `TOPLEVEL_MENUS`, and the chosen item comes back as a `MENU` event. `vshell` shows the focused program's menus next to its name, follows the pointer along the bar, and opens the system menu from the vOS mark: About vOS, Lock Screen, Switch User, Log Out, Restart, and Shut Down. The menu bar and the Dock are frosted glass: the screen behind them, blurred and tinted, redrawn as it changes.
- **C5: the login screen and sessions.** `vdisplay` reads each client's uid with `SO_PEERCRED` and keeps one desk per uid, plus one for greeters; `SET_ACTIVE_SESSION` and `END_SESSION` (root only) switch between them, and a hidden desk's frame callbacks come at a tenth of the rate, so a background session costs almost nothing. `vgreeter`, which `vsession` starts as root, covers the screen with the greeter role over a blurred wallpaper: the date and time, the users as avatars, and a password field that sends `AUTHENTICATE`; `SHOW_LOCK` turns it into the lock screen.
- **Settings.** `vdisplay` shows each session's wallpaper — the `wallpaper` key of the user's `~/.config/vos/desktop.conf` over `/etc/vos/desktop.conf` — scaled to cover the screen with bilinear filtering, re-read at every session switch, with the painted gradient as the fallback. The system file's `scale` key sets the screen scale, and `vshell` takes the Dock from the file the `dock` key names. `RELOAD_SETTINGS` lets a settings program apply a change at once. `settings.vl` reads the file the way `vsettings` and `vprefs` write it, and `image.vl` holds the PPM and BMP readers.
- **Typography.** `text.SANS`, `SANS_MEDIUM`, and `SANS_BOLD` are Inter Regular, Medium, and SemiBold; `MONO` and `MONO_BOLD` are JetBrains Mono, which `vterm` uses. DejaVu stays installed.
- **The protocol.** All of it is written down in [display-protocol.md](display-protocol.md).

### Phase 23 — Track H1: SIMD for Vitra (Done)

- **RISC-V RVV 1.0 lazy context switching (`kernel/arch/riscv64/cpu.c`, `entry.c`, `proc.c`, `sched.c`):** QEMU RISC-V boots with `-cpu rv64,v=true`. At boot `arch_vec_init()` probes `sstatus.VS` and reads `vlenb`. On a thread's first vector instruction (`OP-V`, vector load/store, or vector CSR), the kernel allocates a `struct rvv_state` (`vstart`, `vcsr`, `vl`, `vtype`, `vlenb`, and `32 * vlenb` bytes) lazily, enables `SSTATUS_VS_INITIAL`, and retries the instruction; genuine illegal instructions still deliver `SIGILL`. Context switches save/restore vector state with `vs8r.v`/`vl8r.v` only for threads that have used RVV. `fork()`/`clone()` copy live vector state, and `execve()`/exit release it.
- **AArch64 NEON/ASIMD:** all 32 128-bit vector registers (`q0..q31`) plus `fpsr`/`fpcr` are already saved and restored on context switch in `arch_fp_save`/`arch_fp_restore`.
- **`AT_HWCAP` & `sched_getaffinity`:** `AT_HWCAP` now reports RVV (`1 << 21`, `0x20112d` on RISC-V) and `FP | ASIMD` (`0x1fb` on AArch64). `sys_sched_getaffinity` zeroes bytes past the 8-byte mask in `cpu_set_t` up to 128 bytes so `CPU_COUNT` and `nproc` agree cleanly.
- **Toolchain `-msimd` / `VOS_SIMD=1` (`toolchain/vos-cc`, `toolchain/vlang-vos`):** enables `-march=rv64gcv -mrvv-vector-bits=zvl -fvectorize -fslp-vectorize` on RISC-V and `-march=armv8-a+simd -fvectorize -fslp-vectorize` on AArch64.
- **4K-row benchmark (`simd_test --bench`, 4096 pixels × 4096 rows = 64 MiB, Apple Silicon host, 2026-12-25):**

  | Operation (4K row) | RISC-V scalar (TCG) | RISC-V RVV (`-msimd`) | Speedup | AArch64 scalar (HVF) | AArch64 NEON (`-msimd`) | Speedup |
  |---|---:|---:|---:|---:|---:|---:|
  | `fill` (`uint32_t`) | 4,656.2 MB/s | **13,114.8 MB/s** | **2.82×** | 14,840.4 MB/s | **108,497.6 MB/s** | **7.31×** |
  | `blend` (src-over) | 1,869.8 MB/s | **2,591.2 MB/s** | **1.39×** | 4,844.8 MB/s | **19,247.6 MB/s** | **3.97×** |
  | `memcpy` | 4,006.3 MB/s | **3,889.6 MB/s** | 0.97× | 43,244.5 MB/s | **47,716.7 MB/s** | **1.10×** |

  `memcpy` lowers to musl's `memcpy()` on both scalar and vectorized paths; `fill` and `blend` emit RVV (`vsetivli`, `vs2r.v`, `vl2re32.v`, `vmul.vv`, `vadd.vv`) and NEON (`dup`, `stp q`, `mul v.4s`, `add v.4s`).

### Phase 23 — Track V: Vitra, steps V1–V8

Vitra is the renderer of Phase 21, brought forward: a tiled software rasterizer in `user/vitra/`, built as `/usr/lib/libvitra.a` with `vitra.h`, `vitra_math.h`, and the vLang module `/usr/share/vlang/vitra.vl`. The design and plan are in `docs/vitra-plan.md`, and the API & architecture guide is in [vitra.md](vitra.md).

- **The API (V1).** Devices with a worker pool (one thread per hart, or `$VITRA_WORKERS`), buffers, textures (BGRA8, RGBA8, R8, RG8, D32F, D24S8, mip chains, 4x MSAA storage), samplers, pipelines, fences, and command lists recorded as a byte stream. A pass clears or loads 64x64 tiles, rasterizes them on all workers, stores them, and resolves MSAA. Swap chains draw into an offscreen texture, a window of the window server (`vd_pixels` and `vd_present`), or `/dev/fb0`. `$VITRA_VALIDATE=1` reports misuse, `$VITRA_STATS=1` prints each pass's times.
- **Geometry (V2, V3).** Vertex fetch (float, unorm8x4, uint16x2; per-vertex and per-instance buffers; u16 and u32 indices with `base_vertex`), triangle lists and strips, clipping against near, far, and a 64x guard band, culling, the viewport transform, 28.4 fixed-point setup with the top-left fill rule, binning with per-tile rejection, quad rasterization with perspective-correct varyings, and depth tests and writes with the write mask. Rendering is deterministic: the same bytes whatever the worker count, which `vitra_test workers_same` checks.
- **Fragment operations and 4x MSAA (V4).** Full front/back stencil test and 8 ops with read/write masks (early and late paths), 12 blend factors (including `CONSTANT`) and 5 blend ops (`ADD`, `SUBTRACT`, `REVERSE_SUBTRACT`, `MIN`, `MAX`), per-sample 4x MSAA coverage with standard sample positions `(-2,-6), (+6,-2), (-6,+2), (+2,+6)` and per-sample depth/stencil/blend/store, and 8x8 block trivial-reject / trivial-accept in `raster.c`.
- **Textures and mipmaps (V5).** `REPEAT`, `CLAMP`, and `MIRROR` addressing, `NEAREST` and `LINEAR` (bilinear) filtering, box-filter mipmap generation, quad-derivative LOD selection (`min_lod`, `max_lod`, `lod_bias`), and nearest-mip / trilinear mip filtering in `vitra_sample_quad()`.
- **Speed and queue ordering (V6).** Incremental edge functions and interpolation planes, an edge-free row-span fast path for fully covered 8×8 blocks, early bin flush for passes exceeding 32,768 triangles, inlined depth tests, integer colour packing, vertex shading and clipping and setup on all workers, per-frame memory kept on the device (fresh blocks were mmapped and faulted in every frame), a pool whose runs do not wait for idle helpers, and asynchronous submission (a submit with a fence returns at once and the fence carries the result; unfenced submits drain pending async work first so submission order is preserved). `-msimd` is passed to Vitra on AArch64 only: QEMU emulates RVV element by element, where the vectorized loops ran 1.7x slower than scalar code.
- **vLang and examples (V7).** `vitra.vl` wraps the handles in classes that destroy themselves and takes shaders as vLang function values, called through trampolines that follow ABI v1 section 6. `Device.wrap()` renders straight into a `display.vl` window's canvas.
- **Programs and conformance (V8).** `/usr/bin/vitra_cube` (instanced lit cubes, the benchmark), `/usr/bin/vitra_cube_vl` (a checker-textured cube written in vLang, in the Dock), `/usr/bin/vitra_obj` (a Wavefront OBJ viewer with orbit and zoom and a Vitra-rendered glyph-atlas frame-time overlay; the default model is a generated torus knot), and `vitra_test` with 34 unit and reference tests in the `vitra` smoke group (including a ±2-channel / ≤0.1% tolerance image checker with PPM diff output, `blend`, `stencil`, `msaa_edge`, `tex_address`, `tex_filter`, `tex_mipmap`, `async_order`, `ref_determinism`, `ref_blend_layers`, `ref_msaa_edge`, `ref_sphere`, `ref_mip_plane`, and `early_flush`). API guide: [vitra.md](vitra.md).
- **Frame times (720x540, the 8640-triangle knot in `vitra_obj`; 2 vCPUs, Apple Silicon host, 2026-12-25):**

  | Stage | RISC-V (TCG), at V3 | RISC-V, now | AArch64 (HVF), at V3 | AArch64, now |
  |---|---:|---:|---:|---:|
  | Front end (vertices, clipping, setup, binning) | 21.0 ms | **7.8 ms** | 4.4 ms | **1.6 ms** |
  | Tiles (rasterizing, shading, writing) | 15.3 ms | **15.7 ms** | 1.2 ms | **1.9 ms** |

  `vitra_cube` with 125 cubes at 640x480 went from about 68 ms per frame to 24 ms on RISC-V over the same period; on AArch64 it draws at the display's pace (57 fps) with about 2 ms of work per frame.



### Phase 24: A Kernel That Holds Up Under Load (Done)

The POSIX surface is wide, but the kernel inside is still its first design: one `proc_lock` (about 250 uses) for scheduling, one global run list scanned on every switch (`pick_next_locked`), one `fs_mutex` for the whole file system, and a block driver that spins on its used ring with one request in flight. Phase 24 makes the kernel trustworthy and inspectable when many harts are busy, before any new system calls. It follows the survey of 2026-12-25 ("vOS advanced features") and a first build on a stranger's machine (Ubuntu 24.04, clang 18, TCG, 4 harts).

**Step 0: what the Ubuntu build found.** User programs keep `.sdata` (clang 18 puts small globals there; `user.ld` left it next to `.rodata` on a read-only page, and `hello` failed with `ENOEXEC`). Kernel `printf` takes widths and flags, so `%x` no longer pads to eight digits. RVV is announced and listed in `/proc/cpuinfo` whichever hart boots. vLang's `fill` on a `bool` span no longer emits `bitcast i1 to i8`. The build scripts work on Linux with a distribution LLVM (no Homebrew paths, no Darwin `--build`, compiler-rt with `--sysroot`), and conformance suites can be skipped when their sources cannot be fetched (`SKIP_CONFORMANCE=1`).

**Stage one: tools that make bugs visible** (no prerequisites).
1. **Sanitizers and coverage.** A test build of the kernel with KFENCE (sampled guarded allocations from `kheap`, cheap enough to keep on), UBSAN with a minimal runtime, `-fstack-protector-strong` with a per-thread canary, then KASAN (shadow memory, red zones, a quarantine) and kcov (`-fsanitize-coverage=trace-pc`, a per-thread buffer opened by ioctl) for a future syscall fuzzer.
2. **Tracepoints and record/replay.** `TRACE(event, ...)` writes into a lock-free ring per hart; `/proc/vos/trace` and the `vtrace` command export Chrome trace JSON, viewable as a timeline in a browser. First events: context switches, wake-ups, page faults, system call entry and exit, block requests, and packets. `tests/smoke.py --record` runs QEMU with `-icount shift=auto,rr=record` (and blkreplay), so a failing run can be replayed exactly under gdb.

**Step 2, as built.**
- **Tracepoints.** `kernel/core/trace.c` keeps a ring of 32768 records (40 bytes each) per online hart, allocated the first time tracing starts. `TRACE(event, a, b, c)` costs a relaxed load and a predicted branch while tracing is off; when it is on, the record claims a slot with an atomic increment, so an interrupt on the same hart can trace in the middle of another record, and is published with a release store. The events: context switches (with the next thread's tgid), wake-ups (with the reason), system call entry and exit, page faults (address, access, and the signal if any), thread names (at start, stop, exec, clone, and `PR_SET_NAME`), exits, block requests and completions, and received and sent frames. Starting names every live thread and stopping names them again, so names survive when the rings wrap.
- **`/dev/trace`** (root only) answers `VOSTRACE_START` (with an event mask), `STOP`, `INFO`, and `READ`; the ABI is in `user/include/vos_trace.h`.
- **`vtrace`** (`/usr/bin/vtrace`): `vtrace record [-e EVENTS] [-o FILE] [-s SECONDS] [-- COMMAND]` records a command or a time span and writes Chrome trace JSON (a track per thread with when it ran and each system call as a slice, a track per hart, and tracks for the disk and the network), which `chrome://tracing` and Perfetto open, and prints a summary: event counts, system calls by total time, and threads by time on a hart with their page faults. The `trace` smoke group checks the JSON, block events, and that other users are refused.
- **First finding.** Tracing the desktop showed `vclock` taking 3,700 page faults and 150 `mmap`/`munmap` pairs a second: it repainted after every event, and each present brings an event back, so it drew at the display's rate with a fresh canvas each time. It now repaints when the second changes or the window is resized and keeps its canvas: 138 ms of CPU in 1.3 s became 3 ms in 2 s, and `vdisplay`'s share fell from 38 ms to 1 ms.
- **Record/replay.** `VOS_RECORD=DIR python3 tests/smoke.py ...` records every boot with QEMU's `-icount ...,rr=record`: the disk goes through `blkreplay`, the network through `filter-replay`, `-seed 1` fixes what QEMU itself randomizes (the device tree's `rng-seed`, which the event log does not hold), and each boot leaves `DIR/GROUP-bootN.rr` (the event log), `.img` (the disk at power-on), `.kernel` (the kernel, so a rebuild cannot change the replay), `.json` (the command line), and `.log` (the console). `python3 tests/replay.py DIR/GROUP-bootN [--gdb PORT]` runs it again, the guest doing exactly what it did, and compares the console with the recording, as text (the same bytes can split into lines differently); with QEMU 11.2 a recorded boot through login, shell commands, and power-off replays character for character. QEMU 8.2 (Ubuntu 24.04) replays the boot but stalls at the first console input, so replay needs a newer QEMU. Two more limits, checked with QEMU 11.2: record/replay refuses more than one CPU, so recordings run on one hart and cannot capture races between harts; and icount makes a boot about ten times slower (fish's startup most of all). AArch64 recordings use TCG instead of HVF.

**Stage two: remove the three biggest serial points.**
3. **Asynchronous block I/O.** virtio-blk completes by interrupt with many requests in flight, each with a callback and a wait channel, then a small block layer: request merging, read-ahead, and flushes.
4. **EEVDF and per-hart run queues.** A run queue per hart (ordered by virtual deadline, with its own lock), weights from `nice`, lag, work stealing for idle harts within `cpu_mask`, real-time classes above it, and `proc_lock` split into run-queue, process-table, and wait-channel locks. Success: the desktop stays smooth under `make -j` without `vdisplay` at `SCHED_RR`.
5. **ASIDs.** `satp` and `TTBR0` ASIDs allocated by generation, so switching address spaces stops flushing the whole TLB.

**Step 4, round 1, as built: EEVDF on per-hart run queues** (`kernel/proc/sched.c`).
- **Run queues.** Each hart has a queue of the runnable threads waiting for it; the running thread is in none, so "queued" means exactly "runnable and on no hart". All state changes already went through `sched_wake_locked()` and `sched_switch_locked()`, so those two maintain the queues.
- **Real-time first.** The highest `SCHED_FIFO`/`SCHED_RR` priority in the queue runs; a preempted real-time thread keeps its place at the front, `SCHED_RR` goes to the back after a 10 ms quantum, `sched_yield()` to the back.
- **EEVDF for the rest.** A thread's `vruntime` advances by its run time times 1024 / weight (Linux's nice table, so `nice` finally matters); its virtual deadline is one 3 ms slice beyond. The eligible thread (vruntime at or below the queue's weighted average V) with the earliest deadline runs. A thread that leaves a queue (sleeping, or moving to another hart) keeps its lag V − vruntime, clamped to one tick, and is placed back at V − lag, so sleeping neither earns nor loses time; new threads start at V.
- **Wake-up preemption, with run to parity.** A woken thread with an earlier deadline than the running one sets the hart's `resched` flag (and sends an IPI), but the running thread keeps the hart for at least 1 ms after it got it: the hart's timer is armed for that moment instead. Without this, every `proc_wakeup_io()` (which wakes all `poll()` sleepers) made a system-call-heavy program switch to each poller on every return, slow enough under TCG to time out `unix_test`.
- **Placement and balancing.** A woken thread goes to the hart it last ran on if that is idle, else any idle allowed hart, else (real-time) the hart running the least important thread below it, else its last hart unless another queue is two shorter. A hart about to idle steals the coldest allowed thread from the longest queue, and each tick evens out queues that differ by two. Affinity changes move queued and running threads.
- **Measured** by `sched_test` (smoke group `sched`) on AArch64 with 2 harts: nice 0 against nice 5 on one hart shares 3.05 : 1 (weights give 3.06; before, 0.99 : 1), and a thread sleeping 4 ms at a time among four CPU hogs wakes 0.46 ms late on average (before, 5.9 ms, with 25 of 150 sleeps more than a tick late; now 2). `vtrace` now prints, per thread, the number of wake-ups and the average and worst wait from wake to running.
- **Round 2a: measured, then shortened.** `spin_lock()` now reports every acquisition that had to wait, by lock name and by where the holder took the lock (`vtrace locks`; `vtrace record` prints the change during the recording). Four clang compiles with thread and socket churn on 4 AArch64 harts showed `proc_lock` spinning for about a third of all CPU time, with waits up to 205 ms; the holders were `proc_wakeup_io()` (every I/O event scanned every thread, twice), the idle loop, and `clone()` (both reaped by scanning every thread). Now sleepers wait in 256 hashed wait queues in sleep order, so a wake-up looks only at its bucket and futex waiters wake first in, first out; the tick checks only the sleepers with a deadline; reaping runs only when a thread became reapable; and a parked hart woken without work goes back to waiting without the lock. Worst waits fell to tens of milliseconds and the total by about 40%, but the remaining holders are context switches themselves (a switch saves and restores FP and vector state and changes address space under `proc_lock`), so the split is still needed. Also reported to Gemini: the global `kheap` and `virtio_blk` locks are next in line.
- **Round 2b: what the measurement pointed at next.** Pollers (poll, select, epoll_wait) were woken by every pollable change in the system and rescanned every descriptor. Now a scan fills a poll table: each poll operation names the wait channels whose wake-up may change its readiness (pipes, ttys, ptys, unix sockets, eventfd and timerfd, message queues, inotify, epoll), and the poller sleeps woken by those alone. A file whose poll operation names none (TCP and UDP sockets, signalfd, input devices, the framebuffer, for now) makes the scan fall back to the global poll generation, as before. Process slots are now allocated before taking `proc_lock` and freed after dropping it, since waiting for the heap lock there held up every scheduler. Same load: `proc_lock` waiting fell from about 3 s to about 75 ms, and the worst wait from 28 ms to 1.5 ms.
- **Round 2b, measured again on an idle 20-core host** (the Mac's numbers swing with its load, and the 75 ms above was one lucky run): the same load takes 6.0 to 6.9 s instead of 7.6 to 8.2 s, the worst `proc_lock` wait fell from 7.6 to 9.3 ms to 4.3 ms, and the heap lock no longer waits at all (it waited 600 to 700 ms per run) since `kmalloc` looks only at free blocks of about the right size (64 free lists binned by size) instead of walking every block. But `proc_lock` still waits about 3 s per run on 4 harts, mostly in context switches and wake-ups, so the split below is needed.
- **Round 2c, first part: switching without the lock.** A context switch decides under `proc_lock` what runs next and where the previous thread goes, then drops the lock (interrupts stay off) for the expensive part: saving and restoring FP and vector registers, changing address space, and switching stacks. A thread is `on_cpu` from being picked until its hart has switched away from it, and until then no other hart picks it, steals it, or reaps it, and ptrace waits before reading its FP registers. The context switched to clears the flag and takes the lock again, so callers see no difference. Same load on the idle host: `proc_lock` waits 56,505 times for 1.5 s in all, worst 1.4 ms (before: 172,452 times, 2.6 s, worst 4.2 ms).
- **Round 2c, rest (if still needed): splitting `proc_lock`.** About 100 sections take it, most in signal, ptrace, timer, eventfd, inotify, mqueue, and procfs code, and many test `p->state` and wake under it. The plan is Linux's: a per-hart run-queue lock for switching and queues, a per-thread lock for state changes, and `proc_lock` left for the process table and groups.
- **Round 2c, part 2: measured first, then the two cheap holders.** On the idle host with 4 AArch64 harts, the load above waited on `proc_lock` about 540 ms per run (16,800 waits, worst 1.5 ms) once part 1 had landed. The tick and signal delivery were two of the largest holders, and neither needs the lock most of the time. Now a tick takes the lock only when a sleeper or timer is due, a load sample is due, or another queue is two longer than its own; otherwise it charges the running thread and checks real-time throttling, using per-queue counts of real-time threads, on its own hart. A return to user mode with no signal pending, nothing to restart, and no stop or ptrace event takes no lock either. Same load: 314 ms in 9,600 waits (worst about 1 ms); the tick fell from 56 ms to 13 ms, and signal delivery (51 ms) is no longer among the holders above 12 ms. What is left is the switch itself (sleep, wake, yield, the idle loop), about 1.4% of the harts' time. The full split would only win that back at the cost of a rewrite of every state change, so it waits until a load shows it is needed. A lock-free wake-up of an empty wait queue was rejected: callers that check their condition under `proc_lock` and wake without it would lose wake-ups.

**Stage three: built on stage two.**
6. **vFS v4: a metadata journal and a write-back cache**, ordered mode like ext4, replayed at mount, with crash injection in the smoke tests (kill QEMU at a random moment; fsck must be clean). Then `fs_mutex` split into per-vnode locks and a dentry cache.
7. **epoll ready lists and an io_uring subset** (read, write, readv, writev, openat, close, accept, recv, send, poll_add, timeout; Linux's ABI, no SQPOLL).

**Step 7, part 1, as built: epoll ready lists** (`kernel/fs/epoll.c`). When an item is polled, a poll table captures the wait channels its file's poll operation names, and the item subscribes to them; `proc_wakeup_io()` on one of them puts the item on its instance's ready list and wakes the instance, and `epoll_wait()` polls only the items on that list (in batches of 16, on the stack). A level-triggered item that is still ready goes back on the list, an edge-triggered one waits for the next wake-up, and an item not reported for want of room goes back at the head, so a small `maxevents` still reaches every ready item in turn. Files whose poll operation names no channels (TCP and UDP sockets, signalfd, input, the framebuffer, for now) stay on the list for good, as before. Measured by `sched_test` (`epoll round trip`): a ping-pong through pipes with 400 idle pipes in the set took 132 to 378 µs per round trip and now takes about 2.4 µs, the same as with none (most of the old cost was the heap walk that every `epoll_wait()` allocation made past every live pipe).
**Step 7, part 2, as built: an io_uring subset** (`kernel/fs/io_uring.c`, syscalls 425 to 427). Linux's ABI: `io_uring_setup()` returns a descriptor whose rings are mapped with `mmap()` at Linux's offsets (one mapping serves both rings), and `io_uring_enter()` submits and waits. Supported: nop, read, write, readv, writev (at an offset or at the file position), fsync, openat, close, accept, recv, send, poll_add, and timeout (relative, absolute, or after N completions); no SQPOLL, fixed files, registered buffers, or linked requests. Requests run in the submitter's context. One whose file is not ready is parked with the wait channels its poll operation named, as epoll does, and `io_uring_enter()` sleeps woken by those channels and the earliest timeout. A full completion queue keeps completions in order (`IORING_FEAT_NODROP`). `uring_test` (in the `kernel` group) checks it. On an idle host under TCG (RISC-V): 1.66 µs per 64-byte read with `read()`, 1.40 µs batched 32 per enter; 0.97 µs per `getppid()`, 0.35 µs per batched nop. Under HVF (AArch64), where a system call costs about 0.15 µs, batching gains nothing for reads that never wait.
**Fixes from the 2026-12-26 stress test and syscall fuzzing** (in 5a10064 with Gemini's networking fixes, checked by `regress_test`, whose cases are the reports' reproducers; `regress_test NAME` runs one):
- `fcntl(F_SETFL)` kept only the access mode and `O_APPEND | O_NONBLOCK`, so it cleared `O_PATH`: a descriptor opened with `O_PATH`, which skips the permission check, became readable and writable (any user could rewrite `/etc/passwd`), and closing one for a FIFO dereferenced NULL. It now changes only those two flags, and refuses `O_PATH` descriptors with EBADF.
- `ns_lock` is re-entrant for the thread that holds it: path lookup following `/proc/<pid>/cwd` or `/proc/<pid>/fd/N` built the link's text with `vfs_dir_path()`, which took it again, so `mkdir("/proc/self/cwd/x")` waited on itself and a reader queued behind a waiting writer; then every path lookup in the system hung.
- PI futexes change the user word only by compare-and-exchange (`user_cmpxchg_u32()`), as do robust-list cleanups: a user-space unlock between the kernel's read and write was lost, leaving the lock owned by a thread that had released it (two threads hung within a second). On a read-only page they return EFAULT instead of retrying forever.
- PI futexes inherit priority, one level: the owner runs at least at the priority of its most important waiter until it unlocks (`rt_base` and `pi_boost`). The report's inversion (300 ms of work under a lock, a medium thread spinning 2 s, a high one waiting) now waits 299 ms instead of 2978 ms; Linux takes 259 ms.
- Page-cache reclaim no longer stops at the first file whose lock is busy: it asks that lock's holder to free pages when it unlocks (a reader holds it for every read), and goes on to the next file; allocation reclaims until there is room instead of once; the file being read gives up pages away from where it reads. `MemAvailable` counts only cache that reclaim can free. Anonymous memory beyond MemFree while a reader holds a cached file was OOM-killed and is now granted. Mapped cache pages could not be reclaimed then; see the next item.
- Real-time throttling as Linux's default: real-time threads get 950 ms of each second on a hart while an ordinary thread waits there; a busy SCHED_FIFO thread left nothing to the others (and could starve init), now about 5%.
- `PANIC` stops the other harts (an IPI, and harts spinning on a lock halt), instead of leaving them running with the panicking hart's locks held.
- `/dev/fd/N` nodes have operations (`utimensat(AT_SYMLINK_NOFOLLOW)` on one dereferenced NULL).
- Poll operations of TCP, UDP, and packet sockets, signalfd, input, and the framebuffer now name their wait channels, so no file falls back to the global poll generation.
- Mapped cache pages are reclaimed too. Every address space is on a list, and when reclaim finds no unmapped clean page it takes down the read-only entries that map the least recently used file's clean pages, in every address space whose lock it can take without waiting, then frees the pages; they are faulted in again from the file. Written pages of shared mappings stay, since they are dirty. A fault reclaims before taking its own address space's lock, so a process can also give up pages that it maps itself. Before, a process that mapped a large file and then needed memory, or another one that needed it meanwhile, was killed for lack of room (`regress_test reclaim_mapped`; `/proc/vos/mm` counts the pages as `reclaim_unmapped`).
- Not reproduced: an exited group leader never reaped (600 tries of killing multithreaded children that exit, exec, and sleep; the check stays in `regress_test reap`).

8. **Capability file descriptors** (Capsicum: rights on `struct file`, `cap_enter`), first for `vview` and `vfiles` through files the shell opens for them.
9. **Huge pages**: 2 MiB pages for the direct map and the framebuffer, then aligned anonymous memory, once the page allocator can hand out 2 MiB blocks.

**Later:** namespaces and Landlock-style path rules, an eBPF subset (tracepoint filters, seccomp-bpf), CFI (stack protector first, PAC/BTI, Zicfiss/Zicfilp, MTE), snapshots, and a hypervisor on RVA23.

**Who does what.** Claude: step 0 (except the build scripts), 2, 4, and 7. Gemini: the build scripts of step 0, 1, 3, 5, 6, 8, and 9. Within a stage the steps are independent. Every step lands with a smoke test that reproduces what it fixes, and from stage two on, with before-and-after numbers from step 2's traces.

### Phase 27: vOS Native Design (Planned)

Linux compatibility stays as it is; this phase adds vOS's own design next to it. Eight decisions (2026-12-26):

| # | Area | Choice | Reference |
| --- | --- | --- | --- |
| 1 | Native interface | Mach-style ports: a port is a kernel message queue; processes hold receive and send rights; messages carry data, send rights, and memory regions. Short messages in registers, direct handoff to the receiver, large data as copy-on-write or moved pages. File systems and networking stay direct kernel calls. | XNU Mach, L4, seL4 |
| 2 | Priority | QoS classes as the outer band, `nice` only within a band, real-time threads throttled (already 950 ms/s). Per-thread, not per-process. | macOS QoS, Linux EEVDF |
| 3 | Low memory | Reclaim clean cache, compress anonymous pages, suspend and page out background programs by QoS, swap, ask the user, and only then kill; the login session, shell, and desktop are never candidates. | macOS compressor, zswap, PSI |
| 4 | Security | Linux level: users, groups, permissions, Capsicum (done). No code signing or entitlements. | Linux, FreeBSD |
| 5 | File system | vFS goes the ext3 → ext4 way and leaves room for copy-on-write: feature bits, metadata checksums, extents, block reference counts, `FICLONE`. | ext4, XFS reflink, APFS |
| 6 | Drivers | Core virtio drivers stay in the kernel; new peripheral drivers run in user space and talk over ports. | IOKit + DriverKit |
| 7 | Services | launchd-style: services are described by files, restarted when they crash, and later started when the first message reaches their port. | launchd |
| 8 | Concurrency | A system thread pool with QoS-tagged work; the kernel tells the pool when one of its threads blocks. vLang `spawn` runs on it, with preemption. | GCD, XNU workqueue |

Also: the window server keeps drawing title bars, but a window may extend its content under the title bar (full-size content) and name its own drag regions; desktop programs ship as self-contained `.app` directories.

**What already exists.** The stress and fuzzing fixes above cover the urgent items (`O_PATH`, `ns_lock`, PI futexes and inheritance, page-cache reclaim with readers, real-time throttling). Still open: a failed user allocation kills the faulting process (no victim choice), vLang's thread pool has no preemption (a busy task starves later `spawn`s), there are no ports, no service manager (`/etc/rc` services are not restarted), no feature bits or home-location checksums in the vFS superblock and metadata.

**Stages.**
1. **Independent.** vLang runtime preemption; full-size content windows and `.app` bundles with a launcher; low-memory victim choice (a never-kill list, choice by memory use, a pressure event to `vsession`); vFS v5 format (feature bits `compat`/`ro_compat`/`incompat`, checksums on all metadata), with `mkvfs.py` and `fsckvfs.py`. Per-thread QoS and `nice` (decision 2) are developed separately; done, see [qos.md](qos.md).
2. **Ports and launchd.** Port objects and rights, messages with ports and memory regions, ports usable as file descriptors for epoll and io_uring, the register convention for short messages on RISC-V and AArch64; launchd as a child of init that takes over `/etc/rc`'s services and restarts them, then on-demand start once ports exist. The handoff fast path waits for stage 3, because it changes the scheduler's switch path.
3. **After per-thread QoS.** The direct-handoff fast path and QoS inheritance for port requests; the kernel workqueue (block and wake notices) and vLang `spawn` on the system pool; anonymous-page LRU, a compression pool, swap, and the "close a program" dialog from `vsession` and `vdisplay`.
4. **Extensions.** The user-space driver interface (MMIO mapping, interrupts as port messages, DMA memory, matching through launchd), first with virtio-rng; extents, block reference counts, and `FICLONE`; launchd as PID 1.

**Visor, alongside.** The `Visor` UI framework (Next Horizons item 5) moves into this phase as Claude's parallel track; it needs vLang language work, not ports or QoS. Its first version talks to `vdisplay` over the existing socket protocol; ports can come later. Order on Claude's side: vLang preemption; the port API written down (so launchd is not kept waiting); full-size content windows, `.app` bundles, and Visor **V1** (`visor.core`: window, run loop, events, dirty-rect drawing) together; the port implementation, then Visor **V2** (`visor.kit`: layout and core widgets) with the vLang proposals it needs (generics and traits, named and default arguments, trailing closures; each proposed before it is built); after per-thread QoS lands, the handoff path and QoS inheritance, then Visor **V3** (declarative layer) and **V4** (Vitra backend, animations, desktop apps moved over).

**Who does what.** Claude: vLang preemption, full-size content and `.app` (stage 1), ports (stage 2), the handoff path, QoS inheritance and `spawn` on the pool (stage 3), user-space drivers (stage 4), and Visor V1–V4 alongside. Gemini: low-memory victim choice and vFS v5 (stage 1), launchd (stage 2), the workqueue and compression/swap/dialog (stage 3), extents and reflinks (stage 4).


### Phase 28: Speed and Maturity

What Phase 27 and the Next Horizons below leave open, in two tracks of about equal size (planned 2026-12-27). fish 4, which needs a Rust target, stays later.

- **Claude:** vLang small-object allocation and compile-time hotspots (`bench/trees.vl` is now 330 ms against 240 for C and 150 for Go); vLang SIMD vector types and `parallel_for` on the system pool (syntax proposed first); `vview`, `vprefs`, and vshell's windows moved to Visor, with the remaining desktop double-buffer and state-cache items; QoS lent by queued port requests and through futexes, and the `sched_yield()` lock contention noted in [qos.md](qos.md).
- **Gemini:** a per-hart page cache, fault-around, and targeted TLB shootdowns; an opt-in thread-caching allocator (mimalloc); clang at `-O2` with ThinLTO, precompiled libc++ headers, and a terminfo database; vLang `cp`, `mv`, `rm`, `sort`, `find`; `sudo` or OpenDoas, DNS from DHCP, I/O throttling for background QoS, and a real `SCHED_IDLE`.

Status (2026-12-27): done.

- vLang `simd<T, N>` (lanes a literal 2 to 64, lowered to LLVM vectors: NEON on AArch64, scalar lanes on RISC-V without V) and `std.parallel_for` / `parallel_chunks` / `parallel_reduce` on the spawn pool, whose bodies may not write captured variables. vdisplay blends alpha windows, fades, and the wallpaper crossfade eight pixels at a time with the same pixels as before: on a native AArch64 core `over` takes 0.31 ms instead of 4.6 ms for a 1280x800 frame and `mix` 0.27 ms instead of 1.2 ms.

- The per-hart page cache, fault-around, and targeted TLB shootdowns.
- mimalloc as an opt-in allocator (`VOS_MALLOC=mimalloc`, `-lmimalloc`, or `LD_PRELOAD`), linked into the native `vlangc` by default ([mimalloc.md](mimalloc.md)). clang at `-O2` with ThinLTO, precompiled headers, and terminfo were already done in Phase 22.
- vLang `cp`, `sort`, and `find` in `/bin` in place of BusyBox's (`mv` and `rm` were already).
- I/O throttling for the background band, and `SCHED_IDLE` as its own weight that never preempts ([qos.md](qos.md)). `doas` and DNS from DHCP were Phase 22.
- vLang small objects from per-thread slabs: `bench/trees.vl` 340 to 210 ms (C 240, Go 150).
- QoS lent by queued port requests and through PI futexes, and `sched_yield()` without `proc_lock` when nothing else is runnable.
- `vprefs` and `vview` on Visor, with drag and drop and context menus in Visor.
- Double-buffered windows in `display.vl`, and Virgl state emitted only when it changes.

### Phase 29: What Is Left (Done, 2027-01-02)

Everything Phase 28 and the Next Horizons leave open, all on Claude's side (planned 2026-12-27). Resumed 2026-12-30 with item 7, conformance, first.

1. **Rust for vOS, then fish 4 (Done, 2027-01-01).** A Rust target for each architecture (musl-based, like the C toolchain), `std` building against vOS's libc, cross-compiled first, then fish 4 in place of fish 3. Results are below.
2. **vLang SIMD, second tier (Done, 2027-01-02).** `@target_feature(...)` with runtime CPU dispatch, RISC-V V and AArch64 SVE (scalable lanes) where `simd<T, N>` lowers to scalar code today, and per-architecture intrinsics modules. Syntax proposed first.
3. **vLang concurrency, second tier (Done, 2027-01-02).** A work-stealing executor behind `std.parallel_*` that programs can replace, and lightweight async tasks on pluggable executors (Next Horizons item 6, L1 and L2). Syntax proposed first.
4. **vLang memory model leftovers (Done, 2027-01-02).** Moving locals at their last use, not only temporaries, and the vOS latency figures that [memory-model](https://github.com/Voltline/vLang/blob/main/docs/memory-model.md) still lacks.
5. **A kernel module in freestanding vLang (Done, 2027-01-02).** One driver or file-system piece off the hot path, to judge whether `--freestanding` is ready for the kernel (vLang Phase 8's last item).
6. **Measurements before defaults (Done, 2027-01-02).** The refault protection window under longer mixed workloads, and `--lifetime-placement` on real programs (`vlangc`, `vdisplay`, `vterm`), before either becomes the default.
7. **Conformance (Done, 2026-12-30).** Rerun musl `libc-test` and the Open POSIX Test Suite against POSIX.1-2024 and fix what fails. Results and the reasons are below.
8. **Small items (Done, 2027-01-02).** Parameter names for built-in std/net/os functions in completion and signature help, and telnet left only as a loopback convenience now that SSH exists.

**Item 1 results (2027-01-01).** Details in [rust.md](rust.md).
- **Targets:** `riscv64-vos-linux-musl` and `aarch64-vos-linux-musl` (`toolchain/rust/*.json`): Linux system calls and musl, `target_os = "linux"`, `target_env = "musl"`, `target_vendor = "vos"`, static executables linked by `vos-cc`. They are named like the C triples rather than `riscv64gc-unknown-vos`/`aarch64-unknown-vos`, because autoconf's `config.sub`, which some crates' build scripts run, rejects `riscv64gc` and reads an OS field `vos` as Stratus VOS.
- **Building:** `toolchain/vos-cargo` runs cargo for `VOS_ARCH`'s target with Rust 1.100.1 (pinned, installed by rustup with `rust-src`), compiles `std` from source against the sysroot's musl (`build-std`), and points the `cc` crate at `vos-cc`. `toolchain/build_libatomic.sh` adds a `libatomic.a` to the sysroot for crates that link it by name.
- **fish 4.9.3** replaces fish 3.7.1 (`toolchain/build_fish.sh`): one program with its functions and completions inside, so `/usr/share/fish` is gone, and `fish_indent` and `fish_key_reader` are links to it. fish 4 asks the terminal for its device attributes and waits up to 10 s for the answer; `vterm` and tmux answer, and the smoke harness, `perf.py` and `pty_test` now answer too.
- **Checks:** `/usr/vos/bin/rust_test` (files, threads and their locks, thread-local storage, time, processes and pipes, TCP, UDP and Unix sockets, randomness, unwinding, 128-bit arithmetic) and a new `rust` smoke group, which passes on both architectures. The other smoke groups give the same results with fish 4 as with fish 3, fish 4 runs interactively in `vterm`, and ripgrep 16.0.0 cross-compiles and runs.
- **Then (2027-01-01):** rustc and cargo 1.100.1 run on vOS itself, with the vOS target as the host (`toolchain/build_rustc.sh`, rustc patched with the two targets built in): on both architectures rustc compiles and links a program with the system's clang, and cargo builds and tests a crate with a build script and a procedural macro offline (the `rustc` smoke group). compiler-rt's `__clear_cache()` is in the RISC-V sysroot too, so PCRE2's JIT, and ripgrep with `--features pcre2`, work on both. The `journal` smoke group no longer stops on a name it lacked. The build is easier to set up: `make doctor`, one `vos.conf` for mirrors of every download, Homebrew's rustup, and fish's Codeberg dependency from GitHub.

**Items 2 and 3, first steps (2027-01-02).** The syntax was proposed first and the user picked the options; this is the part that is in vLang now (vLang's [types](https://github.com/Voltline/vLang/blob/main/docs/reference/02-types.md) 2.9.1 and 2.9.2, [concurrency](https://github.com/Voltline/vLang/blob/main/docs/reference/09-concurrency.md) 9.8 and 9.9).
- **Item 2, `@target_feature` and `cpu.has`:** a function marked `@target_feature("v")` (also `neon`, `sve`, `sve2`, `dotprod`, `avx2`, `fma`, `avx512f`) is compiled with that extension. The compiler allows a call to it only inside `if (cpu.has("v"))`, from a function with the same extensions, or in `unsafe`, so the fallback path cannot be forgotten. `cpu.has` and `cpu.vector_bytes` read `AT_HWCAP` (and `vlenb` or `PR_SVE_GET_VL`) once; vOS's RISC-V kernel already sets the V bit when it enables RVV, so on vOS RISC-V `cpu.has("v")` is true, and `toolchain/build_vlangrt.sh` now builds `vlang_cpu.c` into `libvlangrt.a`.
- **Item 2, scalable `simd<T>`:** `simd<T>` without a lane count is as wide as the machine's vector registers (RVV at LMUL 2, one SVE register), usable only inside such functions. Loads and stores take a mask for the tail (`simd<T>.active(i, n)`), so one loop covers any length with no scalar remainder. Checked under qemu-user with RISC-V V off and at VLEN 128, 256 and 1024, and AArch64 with SVE off, at 128 and 256 bits and on `max`: the same results each time.
- **Item 3, executors:** `spawn(on: ex, qos: q) { ... }`, `std.parallel_*(..., on: ex)` and `std.set_default_executor(ex)` take any class that implements the built-in `Executor` interface (`submit(job, qos)`, `workers()`). `std.pool()` is the runtime's pool, now work-stealing: a task spawned on a worker goes to that worker's own deque and idle workers steal the oldest ones, while tasks from other threads and of another QoS still go through the global queues (on vOS still by QoS band, over the kernel workqueue). `std.threads()` runs each task on its own thread.
- **Item 3, tasks with results:** `spawn -> T { ... }` gives a `task<T>` (`wait()`, `done()`), and `task_group<T>` takes results in the order they finish (`next()`) or in the order added (`all()`).
- **Checks:** vLang's suite 318 of 318 and the cross tests 63 of 63 on Linux hosts; the runtime was compiled for both vOS architectures with the flags above but not booted on vOS yet.
- **Left for the next steps:** the per-architecture intrinsics modules (`arch.rvv`, `arch.neon`, later `arch.sve`), SVE in the AArch64 kernel (enabling it, its state in context switches, signal frames and `ptrace`), `simd.each` and `@dispatch`, RVV lowering with the vector length instead of masks; `async`/`await` on executors and Visor's event loop as an executor. All done the same day, below.

**Items 2 and 3, the rest (2027-01-02).** Syntax picked by the user: a `for` loop for strip mining, one body compiled several times for `@dispatch`, and Swift-like `async func` with `await`. In vLang: [types](https://github.com/Voltline/vLang/blob/main/docs/reference/02-types.md) 2.9.2 and 2.9.3, [concurrency](https://github.com/Voltline/vLang/blob/main/docs/reference/09-concurrency.md) 9.10.
- **Strip mining:** `for (i, m) in simd<T>.steps(n) { ... }` gives each round's start and the mask of its lanes, so one loop body covers any length. For scalable `simd<T>` on RISC-V it lowers to `vsetvli` with the remaining count, and the masked loads and stores become `vle`/`vse` with that vector length and no mask; on SVE it is `whilelo` as before.
- **`@dispatch("sve", "neon")`:** the function body is compiled once per listed extension and once without; the first call picks the first extension `cpu.has` reports, in the order written, and later calls go straight there.
- **`arch.neon` and `arch.rvv`:** built-in modules for instructions that `simd<T, N>` cannot express: NEON table lookups, dot products, pairwise adds, widening multiplies, `sqrdmulh`, bit reversal; RVV `vrgather`, slides up and down, and `vcompress`, for the element types of scalable `simd<T>`. Each is allowed only on its architecture and where its extension is known to be there, like a `@target_feature` function.
- **`async func` and `await`:** async functions are stackless coroutines (LLVM's switch lowering, one heap frame per call, freed when the function returns). `await` takes a `task<T>` or a call of an async function; when the task is not done, the coroutine registers itself with the task and returns its thread, and it is resumed on its own executor when the task finishes. `async { }`, `async -> T { }` and `async(on: ex, qos: q)` start one from ordinary code; captures follow `spawn`'s rules. Async functions can only be called with `await`, and `await` only appears in async bodies (not in `defer`), so a blocking call cannot hide in one. `llc` does not split coroutines, so the native vlangc on vOS compiles a program that has them with `/usr/bin/clang`.
- **Visor's loop as an executor:** `app.main()` (`loop.main()`) is a `MainExecutor` that runs jobs on the UI thread between events, woken by a pipe; async code started on it is resumed there after every `await`, so it can touch views ([visor.md](visor.md)).
- **SVE in the AArch64 kernel:** with SVE present, each CPU lets EL1 use it and caps the vector length at 512 bits (`ZCR_EL1`), so the registers fit in a signal frame's 4 KiB of records. A thread's first SVE instruction traps (`CPACR_EL1.ZEN`) and gets room for z0–z31, p0–p15 and FFR, filled from its NEON registers, like RVV's lazy state on RISC-V; context switches save and restore it only for such threads, `exec` drops it, and `fork` copies it. Signal frames carry Linux's `SVE_MAGIC` record after the NEON one and `rt_sigreturn` restores it, `ptrace` reads and writes `NT_ARM_SVE`, `AT_HWCAP` has the SVE bit, and `prctl(PR_SVE_GET_VL)` answers with the length (`PR_SVE_SET_VL` accepts only that one).
- **Checks:** vLang's suite 336 of 336 (LLVM 23 on macOS, 20 and 18 on Linux) and the cross tests 81 of 81, now with async, under qemu-user at RVV VLEN 128, 256 and 1024 and SVE 128, 256 and 512 bits. On vOS, `simd_test` gained an SVE part (threads, fork, a signal handler that clobbers the registers, the signal record, `NT_ARM_SVE`), and `vlang_simd_test` runs the steps loop, `@dispatch` and async on the system itself. Under TCG with `-cpu neoverse-v1` (`VOS_CPU=neoverse-v1 VOS_ACCEL=tcg`; `-cpu max` does not boot vOS, with or without this change) the kernel group passes with SVE at 256 bits; without SVE both tests skip that part. The kernel group now runs with 512 MiB, as `regress_test`'s mapped-file reclaim needs since the default became 1 GiB. `visor_test` checks that async code on the main executor resumes on the loop's thread. On RISC-V (TCG on a Linux host), `core` and `toolchain` pass and `vlang_simd_test` takes the RVV path; in the kernel group every program passes up to `regress_test`'s last timing steps (priority inversion, real-time throttling), which go silent past the harness's 20 s with the kernel from before this change too, so that is left open.

**Items 4, 5, 6 and 8 results (2027-01-02).**
- **Item 4, last-use moves:** vLang now moves a local, not only a temporary, into a `let`, an assignment, a container's `push`/`insert`/`send`, a `mutex`/`rwlock` `set`, and struct, enum and list literals at its last use, when no later use, loop iteration, or closure can read it. The rules and all figures are in vLang's [memory-model](https://github.com/Voltline/vLang/blob/main/docs/memory-model.md) section 12. On vOS, `bench/*.vl` and the new `bench/latency.vl` were built with `toolchain/vlang-vos` by the compiler before and after the change and run on a 1 GiB, 2-hart QEMU (TCG) of each architecture, three runs of each with `vbench` (shortest time, largest peak), and `latency` three more times for its frame times: most benchmarks move by less than 5%, `latency` is 2–7% faster, and its p99 frame is mostly within a fifth of the median on both architectures; one frame in a thousand is 10 ms slower while the cycle collector runs.
- **Item 5, freestanding vLang in the kernel:** `/proc/cpuinfo` now comes from `kernel/vl/cpuinfo.vl`, with the same output as the C it replaces on both architectures. The Makefile compiles it with `vlangc --freestanding --target <kernel triple> -emit-ir` and then clang with the kernel's own flags (code model, RISC-V soft-float ABI, AArch64 general registers only), and builds vLang's core runtime (reference counting, strings, vectors, deques, maps) the same way with `-DVLANG_FREESTANDING_NO_TLS`. `kernel/core/vlang_glue.c` hands the runtime `kmalloc`/`kfree` and turns its panics into `PANIC`; the kernel gained `memmove` and `memcmp`, and the sanitizer kernels link the same objects. vLang's core runtime now holds the f-string buffer too, so it needs nothing from the kernel but `memcpy`, `memmove`, `memset`, and `memcmp`. Verdict: `--freestanding` is ready for kernel code off the hot path. Limits: formatting floats is still in the hosted runtime (and the RISC-V kernel cannot use floating point), and `std`'s per-thread counters are one global set without thread-local storage.
- **Item 6, refault protection window:** `/proc/vos/mm` shows `refault_window_ms` and takes `refault_window_ms N` (0 turns protection off, at most 10000). `swap_test mixed` runs a hot set of a quarter of RAM, touched every 10 ms, beside a batch job that allocates, fills, and frees a share of RAM, a file reader over a tenth of RAM, and a swap file of half of RAM. 60 s runs on 512 MiB, windows 0, 100, 250, and 1000 ms, two runs each, both architectures: with the batch at 60–68% of RAM nothing is reclaimed; at 72% and 75% every window thrashes the hot set alike (hot rounds that stall for 20 to 80 s, 33,000 to 80,000 swap-ins a minute), and the windows differ by no more than two runs of one window. Protection covers at most 16 regions of 64 pages (4 MiB) an address space, which cannot keep a 127 MiB working set in, whatever the window, and reclaim only starts when an allocation finds no free page, so there is no middle ground between no reclaim and thrashing. The default stays 250 ms. What would help is reclaim that starts earlier (a low watermark) and protection sized to the working set, not a longer window.
- **Item 6, a hang found on the way:** before these runs, anonymous memory near RAM made the whole system stop answering (the shell gave no reply for 15 minutes). Every fault counted the reclaimable page cache by walking every slot of every cached file under `page_cache_lock` once free memory was low, picking a file to reclaim walked every slot too, and loading a file page took the pages programs run from before any anonymous page, so every program kept faulting its code back in. Now the acute case is decided before counting, the walks stop at a file's last cached page, a file that is only read is looked at for mapped pages once, and loading a file page compresses cold anonymous pages first (into the pool only, since writing to the swap file would take its lock under the file's). `regress_test`, `swap_test`, `mm_test`, and `kernel_test` pass on both architectures, in the same times as before.
- **Item 6, `--lifetime-placement`:** the hint applies to `new` handed straight to a return or a container, which is 17 of about 100 allocation sites in `vterm` and 10 of about 170 in `vdisplay`. With `vterm` printing about 150,000 lines through `vdisplay`, three runs each on RISC-V, peak memory (`VmHWM`, new in `/proc/PID/status`) was 9.1–9.3 MB for `vterm` either way and 22.1 MB for `vdisplay` against 22.2 MB with the hint. It stays off by default. `vlangc` is C++, so the option does not apply to it.
- **Item 8:** `vlangc lsp` shows the parameter names of the built-in `std` and `net` functions, as it already did for `os`. `telnetd` listens on 127.0.0.1 only (`-b`, in its launchd job), the kernel's local connections honour a listener's bound address (`kernel_test bindaddr`), and `make run` no longer forwards a telnet port: from the host, `ssh -p 2222`. The `users` smoke group logs in with `telnet 127.0.0.1` inside vOS and checks that the host's telnet port is closed.

**Item 7 results (2026-12-30).** Both suites are built in full now: all 485 tests of musl `libc-test` (`63e36e9`) with the suite's own makefile, and the Open POSIX Test Suite from LTP `20260930` (2002 tests: 1750 that run, each from its own directory with a 300 s timeout as the suite's runner does, and 252 that only have to compile; 5 more do not compile because they need glibc's `pthread_rwlockattr_setkind_np` or the Sporadic Server option). `toolchain/posix-test-expected.txt` lists every result expected not to pass, with the reason, and `run-posix-test.sh` prints `OPTS_UNEXPECTED` for the rest.
- **Baseline (musl 1.2.5):** `libc-test` 452 / 483 passed on both architectures; Open POSIX 1831 / 1995 on both.
- **Now:** `libc-test` **485 / 485** on both; Open POSIX **1941 / 2002** on AArch64 and **1941 / 2002** on RISC-V, with no unexpected results.
- **musl:** 1.2.6, built without FMA contraction, with 16 patches in `toolchain/musl-patches` (each with its reason): `aio_cancel` deadlocks and POSIX error reporting for `aio` and `lio_listio`, `pthread_rwlock` `EDEADLK` and hand-off to the waiter of the highest priority, process scheduling calls, thread stacks of the size asked for with a 16 KiB minimum (the old 2 KiB could not take an AArch64 signal frame), `pthread_attr_getstack` defaults, invalid scheduling attributes, `wordexp` (`WRDE_NOCMD`, `WRDE_UNDEF`, `WRDE_DOOFFS`), `regexec` back-references, `strtold` hex rounding, `powf`, `strptime` `%s`/`%z`, `sigismember`, semaphore and shared-memory name errors, and new `pathconf`/`sysconf` names.
- **Kernel:** resource limits (`RLIMIT_FSIZE`, `RLIMIT_NPROC` enforced; `RLIMIT_CPU` since 2026-12-31), real `mlock`/`mlockall` with `RLIMIT_MEMLOCK` and `MCL_FUTURE`, `msync` flags and `EBUSY`, file times updated through shared mappings, at most 65530 regions per address space, `fsync` `EINVAL` on pipes and sockets, message-queue notification on close and with signal 0, `wait` after a `SIGCHLD` with `SA_NOCLDWAIT`, futex wakes by real-time priority, timed sleepers sorted by deadline, and a scheduler pick that walks the run queue twice instead of five times.
- **New:** `/usr/bin/gencat`, POSIX's message-catalog compiler, writing musl's catalog format.
- **Not passing, by design (61 on each architecture):** tests that use the ID of a thread that has ended or been detached, or cancel a thread asynchronously inside `pthread_mutex_lock` (undefined behavior); optional behavior the tests report as `UNSUPPORTED` or `UNTESTED` (Sporadic Server, process contention scope, "may fail" cases, Prioritized I/O); the Thread Priority Protection option, which vOS does not offer but five tests use without checking; `raise` giving `SI_TKILL` like Linux where POSIX only allows `SI_USER`; two `aio` tests that need I/O still in progress when they look; one test that reads an uninitialized name.
- **Still open:** `shm_open/23-1` runs 1000 processes at once; it passes, but under QEMU's emulation it takes about 15 minutes, past the timeout, because the scheduler walks the whole run queue for each pick. A run queue ordered by eligibility and deadline would fix it.

**Shell and utilities (2026-12-31).** yash's POSIX test cases (`tests/*-p.tst`) against `/bin/sh` (Bash 5.2.37) pass 9257 of 10932 on RISC-V and 9263 on AArch64, against 9254 for the same Bash built natively on Linux: what fails is Bash's own behavior. With yash itself as the shell under test, the job-control and signal files pass 4895 of 4896 on both architectures. Fixed from these runs:
- **Pipes hold 64 KiB,** as on Linux. Bash writes a here-document of up to the pipe capacity that it measured on the build machine (64 KiB on Linux and macOS) into a pipe before it starts the reader, so one between 16 and 64 KiB hung. The buffer starts at 4 KiB and doubles as data piles up.
- **`RLIMIT_CPU` is enforced:** `SIGXCPU` at the soft limit and once a second after it, `SIGKILL` at the hard limit (`ulimit -t`).
- **`mkdir -p -m`** gives the directories that it creates on the way the mode `u+wx` plus what the umask allows, as POSIX requires, so that the user can go on into them.
- **The vLang commands take the POSIX options that they lacked:** `grep -f -s` (and a pattern list with newlines splits into patterns; standard input is named `(standard input)`), `sort -m -c -C -d -i` with several `-k` keys, each with its own ordering letters, `ls -f -k -m -q`, `find -atime -ctime -links -group -nouser -nogroup -ok` (`-newer` compares nanoseconds, `-L` reports a directory loop), `rm -i` (and a prompt for a write-protected file when standard input is a terminal), `ln -L -P`, `du -x -H -L`, `df -t` (and the `-P` heading). toybox's tests for these commands go from 303 to 320 passing on both architectures, with none newly failing.
- BusyBox still rejects 21 POSIX options (`diff -c -e -f -C`, `nl -d -f -h -l -n`, `patch -b -l -n`, `timeout -f -p`, `xargs -L`, `ps -p -u`, `more -c -i`, an ISO date for `touch -d`, a list for `expand -t`).

**The missing utilities (2026-12-31).** Of the 56 POSIX.1-2024 utilities that vOS lacked, 49 are there now, so 148 of the 155 are; what each comes from:
- **Written for vOS** (`user/apps/posix/*.c`, in C like `gencat`, installed in `/usr/bin`): `asa`, `at` and `batch` (with `atd`, which launchd keeps running and which runs a job as its user and appends what it writes to `/var/mail/USER`; `/etc/at.allow` and `/etc/at.deny`), `compress` and `uncompress` (compress(1)'s `.Z` format, which ncompress reads and writes too), `csplit`, `ctags`, `getconf`, `gettext` and `ngettext`, `iconv`, `join`, `locale`, `localedef`, `msgfmt`, `newgrp`, `pathchk`, `pax` (pax, ustar, and cpio archives; it also reads GNU tar and newc cpio), `pr`, `what`, `who`, `write`, `xgettext`, `c17` (a script for clang in C17 mode, which defines `_POSIX_C_SOURCE` unless the command line does), and `file` (a script that takes POSIX's `-d`, `-h`, `-i`, `-M`, and `-m` and runs the file project's program, whose own options mean other things; any other option goes to that program as it is).
- **From other projects** (`toolchain/build_posix_tools.sh`, under `/usr`): GNU `m4` 1.4.19, byacc 20221106 as `yacc` (with `liby.a`), flex 2.6.4 as `lex` (with `libl.a`), file 5.45 with its magic database (in `/usr/libexec/file`), GNU CSSC 1.4.1 for `admin`, `delta`, `get`, `prs`, `rmdel`, `sact`, `sccs`, `unget`, and `val`, GNU `cflow` 1.7, and `tput` and `tabs` from ncurses 6.5; `ar`, `nm`, and `strip` are LLVM's `llvm-ar`, `llvm-nm`, and `llvm-objcopy` from the LLVM tree (`build_llvm_tree.sh`), and `ex` is Vim.
- **BusyBox applets turned on:** `logger` (with `syslogd`, which launchd starts and which writes `/var/log/messages`), `crontab` (with `crond`), `fuser`, `mesg`, `man` (vOS has no manual pages yet, so it finds none), and `.Z` files for `zcat`. `/etc/rc` makes `/var/log`, `/var/spool/at`, `/var/spool/cron/crontabs`, and `/var/mail`.
- **How some of them fit vOS:** vOS keeps no utmp file, so `who` and `write` find logins in `/proc`: a session whose leader has a controlling terminal, owned by its user. musl applies only translated names, formats, and yes/no expressions from a locale, so `localedef` installs `LC_TIME` and `LC_MESSAGES` as a musl locale file (in `MUSL_LOCPATH`, or `/usr/lib/locale`) and warns that the other categories keep the C conventions; it takes only UTF-8.
- **Options still not taken:** the CSSC commands want an option's argument in the same word, as historic SCCS did (`admin -fi`, not `admin -f i`), and the BusyBox applets lack `logger -i -f`, `fuser -c -f -u`, and `man -k`.
- **Still missing (7):** `uucp`, `uustat`, and `uux` (UUCP moves files between machines over modem or TCP links that vOS has no use for, and needs its own user and daemons), `talk` (needs the `talkd` network service), `mailx` (needs a mail transport; at's output is a mailbox that `cat` can read), `lp` (vOS has no printing system yet; printers go to user-space drivers), and `cxref` (there is no maintained implementation to port).
### Phase 30: Desktop Design (Done, 2026-12-28)

A designed look and feel for the desktop, ahead of Phase 29: the resize band and cursor fixes, vector painting with a `.vicon` icon format, PNG and theme tokens, a full icon set in a soft-depth style, motion for login, lock, user switching and boot, and a System Settings with thirteen panes. Plan: [design/desktop-design.md](design/desktop-design.md).

### Phase 31: Graphics Performance (Done, 2026-12-28)

Smooth frames, measured: a frame trace, one frame clock, retained layers, fewer copies and the GPU path. Plan: [design/graphics-performance.md](design/graphics-performance.md).

### The Final Goal: vOS 1.0 (Phases 32 to 40)

vOS is finished when a Betterfly client and the Vime input method, both in vLang with Visor, and cross-compiled Chromium and VSCodium run on it and are usable every day. Python and the base libraries come first. Plan and acceptance lists: [design/final-goal.md](design/final-goal.md).

---

## 7. Next Horizons (Post-Phase 21)

The target is the mandatory part of **POSIX.1-2024** plus threads, `mmap`, and job control, measured with musl `libc-test` and the Open POSIX Test Suite. The user-facing goals, a complete Bash environment and **fish**, are reached.

1. **Phases 18 to 21** above.
2. **Faster native compiling.** Measured on 2026-12-23 under QEMU on an Apple Silicon host, for a program that includes `<iostream>`, `<vector>`, and `<string>` (80,431 lines after preprocessing): `clang++ --version` 1.5 s (1.2 s of it in the kernel), preprocessing 8.3 s, a full compile 20.6 s at `-O0` and 20.8 s at `-O2`, and linking 1.0 s. Parsing the headers costs nearly all of it. A precompiled header of the three headers takes 31 s and 16 MiB to build once, and brings the compile down to about 5 s. Most of the rest is TCG emulation, which only real RISC-V hardware removes. On AArch64 under HVF (Phase 19) the same program compiles in 0.6–0.8 s and preprocesses in 0.26 s. What vOS can do:
   - Rebuild clang at `-O2` with ThinLTO instead of `MinSizeRel`, and link a faster allocator (mimalloc) instead of musl's, accepting a larger binary.
   - Ship precompiled headers or a libc++ module for the standard library, and document `-include-pch`.
   - Keep clang's pages in the page cache between runs (they are shared already, Phase 18, Step 5, but the cache may drop them), so starting the 49 MiB clang does not fault it all in from disk again.
   - `make -j` over more harts (Phase 18, Step 1), and threads in clang.
   - A terminfo database.
3. **fish 4 (Done, 2027-01-01):** built with vOS's Rust target ([rust.md](rust.md)).
4. **Later:** an SSH server (it needs Step 3's TCP), `sudo` or OpenDoas, and DNS configuration from DHCP.
5. **`Visor` (first-party vOS-only dual-layer UI framework in vLang; scheduled in Phase 27):** shipped exclusively in vOS's sysroot (not in cross-platform vLang), pairing a UIKit-style imperative/low-level control layer (`visor.kit`: explicit `View`/`Layer` tree, manual `frame` and constraint layout, dirty-rect rendering, full event/focus chain, direct 2D/`Vitra` canvas hooks over `vdisplay` + FreeType) with a SwiftUI-style declarative reactive MVVM layer (`visor`: `State`/`Binding`/`Observable` ViewModel + incremental reconciler mapping directly onto the same `View` tree with seamless escape hatches). Phased: **V1** (`visor.core`: window, runloop, events, dirty-rect backend) → **V2** (`visor.kit`: layout and core widgets) → **V3** (`visor`: declarative reactive MVVM) → **V4** (`Vitra` backend, animations, and desktop apps). Supported via general-purpose vLang proposals (user generics/traits, named/default arguments, trailing/receiver closures, property wrappers/decorators) rather than UI-specific compiler syntax.
6. **High-performance computing in vLang (layered concurrency + SIMD):**
   - *Layered concurrency* (avoiding an opaque Go-style M:N runtime for systems code): **L0** hardware/OS primitives (`Atomic<T>` with explicit memory orderings, OS `Thread` with affinity/priority, futex-backed `Mutex`/`RwLock`/`Barrier`), **L1** data-parallel and customizable work-stealing executors (scoped threads, `parallel_for`/`parallel_reduce` for `Vitra` and compilers), **L2** message passing (`Channel<T>`, `select`, lightweight async tasks on pluggable executors).
   - *SIMD and vector ISA support:* portable fixed-width vector types (`f32x4`/`f32x8`/`f32x16`, `mask<N>`) lowered directly to LLVM vector IR (x86_64 AVX2/AVX-512, AArch64 NEON/SVE, RISC-V RVV), plus `@target_feature(...)` runtime CPU dispatch, architecture-specific intrinsics modules, and explicit alignment (`@align(64)`).
7. **Memory allocation and virtual memory performance:**
   - *Motivation:* profiling Vitra showed that reusing ~1.4 MiB of per-frame temporary buffers cut single-threaded front-end time from 3.17 ms to 0.85 ms and removed multi-threaded contention. Without reuse, musl `mallocng` issues `mmap(MAP_ANONYMOUS)`/`munmap` for every large transient allocation, turning each frame into hundreds of 4 KiB demand-paging traps, page zeroing, kernel lock contention, and cross-hart TLB shootdown IPIs.
   - *Kernel PMM per-hart page cache:* keep a small per-CPU free-page cache for 4 KiB pages so concurrent page faults avoid contending on the global PMM lock.
   - *Finer-grained VM locking and fault batching:* decouple concurrent anonymous page faults from coarse address-space locks where safe, explore small fault-around / `MAP_POPULATE` batch mapping, and reduce unnecessary cross-hart TLB shootdown IPIs on `munmap`.
   - *User-space allocator:* evaluate a thread-caching allocator (such as `mimalloc`) that retains large-block caches for heavy workloads (`clang`, `vlangc`, renderers), alongside explicit frame-arena reuse in engines like Vitra.

In parallel, first-party vLang tools keep replacing BusyBox applets: `cat`, `cp`, `df`, `du`, `find`, `grep`, `head`, `ls`, `ln`, `mkdir`, `mv`, `rm`, `sort`, `tail`, `tee`, `tree`, `uniq`, and `wc` are vLang now.

Known simplifications that remain: telnet sends passwords in the clear (telnetd listens on 127.0.0.1 only, so it takes logins from inside vOS, and SSH is the way in from outside), and the `*_ALARM` clocks do not wake a suspended system (vOS does not suspend).

### Status Snapshot (2026-12-26)

- **Phase 21 Step 4 (VirtIO-GPU 3D / Virgl):** Complete (`412a933`). Verified on WSLg (`tunnel.vsl` 640×480: **6.96×** faster on AArch64, **10.43×** on RISC-V 64) with seamless software fallback.
- **Phase 24 (Kernel Under Load):** Steps 0, 1a/1b (`kernel-san`, `kernel-kasan`, `kcov`), 2 (`vtrace` + record/replay), 3 (async `virtio-blk`), 5 (hardware ASIDs), 6a/6b (`vFS v4` journal + lock split + `dcache`), 7 (`io_uring`), 8 (Capsicum), 9 (2 MiB huge pages), plus `G-a..G-e` stress/fuzz fixes and `C-b`/`C-e` (`proc_lock` trim + mapped page-cache reclaim) are complete.
- **Phase 25 (Desktop Motion, Interaction & Liquid Glass):** Milestone A (`fea09ad`), AA/timezone/live scale reload fixes (`f76adce`), macOS-proportioned resizable Dock + `vlens` (`2494b73`), crystal-clear bilinear Liquid Glass (`482b736`), and `vmon` Activity Monitor are complete; Milestone B/C (Claude): context menus, window motion, Dock magnification and drag and drop (`ace0b6d`), and the GPU compositor (U7: `vdisplay` on Vitra/Virgl with direct scanout, see [vitra.md](vitra.md)) are done.
- **Phase 26 (Performance and hardening, from [perf-audit.md](perf-audit.md)):** desktop side done: no window drop shadow, reused compositor buffers, in-place canvases, per-rectangle flushes, message draining, cheaper glyph blending, Virgl fences and state binds only when needed, vslc bounds fixes (`3516eeb`, `82f7503`, `91a6b03`); vLang borrow analysis for field chains and for-in elements, inlined `vector[i]`, static capture-less lambdas (`bench/trees.vl` 1.43 s to about 0.33 s). Kernel, driver, vFS and runtime items run in parallel.
- **Phase 27 (vOS native design):** in progress; see Phase 27 above. Done: vLang runtime preemption; low-memory victim choice, compressed pool and swap, with the shell's "close a program" alert; vFS v5 (feature bits, metadata checksums), then extents with 64-bit block numbers, block reference counts and `FICLONE`; Mach-style ports ([ports.md](ports.md)); launchd, on-demand start, then launchd as PID 1; the kernel workqueue ([workqueue.md](workqueue.md)); full-size content windows and `.app` bundles ([bundles.md](bundles.md)); user-space drivers with `vrngd` ([drivers.md](drivers.md)); per-thread QoS bands and per-thread nice ([qos.md](qos.md)); Visor V1, V2, and V3 (`visor.ui`, on vLang's new named and default arguments and trailing closures) ([visor.md](visor.md)). The direct handoff for port calls, QoS inheritance through port requests, and vLang `spawn` on the kernel workqueue with per-task QoS. Visor V4: animations, text selection and the clipboard, a dark theme, Vitra views among Visor's, and `vclock` moved to Visor. Suspending background programs under memory pressure, the last part of decision 3 ([qos.md](qos.md), 2026-12-30). Phase 27 is done; for Phase 28 see its status above.
