# Rust on vOS (Phase 29)

vOS has a Rust target for each architecture. Programs are cross-compiled on the host with
`toolchain/vos-cargo` and linked statically against the sysroot's musl, like the C programs.
fish 4, the login shell, is built this way.

| Architecture | Rust target | Target file |
| --- | --- | --- |
| RISC-V 64 | `riscv64-vos-linux-musl` | `toolchain/rust/riscv64-vos-linux-musl.json` |
| AArch64 | `aarch64-vos-linux-musl` | `toolchain/rust/aarch64-vos-linux-musl.json` |

## What the targets are

- **Linux system calls and musl.** vOS's user ABI is Linux's, and its libc is musl 1.2.6 with
  vOS's patches, so the targets are `target_os = "linux"`, `target_env = "musl"`, as the C
  triples (`riscv64-unknown-linux-musl`, `aarch64-unknown-linux-musl`) are. Crates that test
  `target_os = "linux"` (libc, nix, and most of crates.io) build unchanged. `target_vendor = "vos"`
  is what code that needs to know it runs on vOS tests: `#[cfg(target_vendor = "vos")]`.
- **The names.** They have the shape of the C triples on purpose. Some crates' build scripts run a
  C library's `configure` with the Rust target as `--host` (jemalloc's does, for ripgrep), and
  autoconf's `config.sub` rejects the `riscv64gc` that Rust's own RISC-V names use, and reads an
  OS field `vos` as Stratus VOS (`aarch64-unknown-vos` becomes `aarch64-stratus-vos`).
- **Code generation.** The same as Rust's `*-unknown-linux-musl` targets, with two differences.
  AArch64 has no outline atomics (`-outline-atomics`), since the sysroot's compiler-rt has no
  helpers for them, as the C toolchain's `-mno-outline-atomics`. Executables are static and not
  position-independent, as `vos-cc` links them.
- **Linking.** The linker is `toolchain/vos-cc`: musl's `crt1.o`, `libc.a`, LLVM's `libunwind.a`
  (from `build_libcxx.sh`) for unwinding, and compiler-rt's builtins. `toolchain/build_libatomic.sh`
  adds `libatomic.a` (compiler-rt's `atomic.c`) for build scripts that link `-latomic` by name.

## Building

```bash
make                      # the sysroot, fish, and rust_test (ARCH=aarch64 for AArch64)
cd myprogram
VOS_ARCH=aarch64 /path/to/vOS/toolchain/vos-cargo build --release
# -> target/aarch64-vos-linux-musl/release/myprogram
```

- **Toolchain.** `vos-cargo` pins Rust 1.100.1 (`VOS_RUST_TOOLCHAIN` overrides it) and installs it
  with rustup on first use, with the `rust-src` component. It needs rustup, on `PATH` or
  Homebrew's (`brew install rustup`, which is keg-only and puts no `rustc` on `PATH`): it runs the
  toolchain's own `cargo` and `rustc` by their paths (`rustup which`), not through the proxies.
- **Downloads.** Cargo fetches crates from crates.io and git dependencies with the git program.
  `VOS_CRATES_MIRROR` in `vos.conf` (see `vos.conf.example`) takes crates from a mirror of
  crates.io's sparse index, such as `sparse+https://rsproxy.cn/index/`; the crates are the same,
  so `Cargo.lock` holds. `VOS_MIRRORS` applies to git dependencies too, as git's
  `url.insteadOf` for that run. fish's one dependency on Codeberg (`fluent-ftl-tools`) comes from
  its GitHub copy, which has the same commit, since Codeberg cannot be reached from some networks.
  rustup itself takes `RUSTUP_DIST_SERVER` and `RUSTUP_UPDATE_ROOT`, which `vos.conf` can set.
  When cargo fails, `vos-cargo` says in one line which setting to look at.
- **std.** It is compiled from `rust-src` for the target on each build (cargo's `build-std`,
  about 30 s the first time). Custom targets and `build-std` are unstable cargo features, so
  `vos-cargo` sets `RUSTC_BOOTSTRAP=1` for the pinned stable release.
- **C code in crates.** The `cc` crate compiles it with `vos-cc`/`vos-cxx`, and `pkg-config`
  looks in the sysroot.
- `vos-cargo print-target` prints the target's name for `VOS_ARCH`.

## In the image

- **fish 4.9.3** (`toolchain/build_fish.sh`) replaces fish 3.7.1 as `/bin/fish`. fish 4 is one
  program: its functions, completions, and themes are compiled into it, so `/usr/share/fish` is
  gone; `fish_indent` and `fish_key_reader` are symbolic links to it; its PCRE2 is the copy in
  the `pcre2` crate, and it is built without man pages and translations, as fish 3 was.
  `/etc/fish` keeps `config.fish` and vOS's `conf.d/vos.fish`, which now makes the folder that
  fish 4 checks (`~/.cache/fish/generated_completions`) so that its first interactive start does
  not run the Python script that makes completions from man pages in the background.
- **`/usr/vos/bin/rust_test`** (`user/apps/rust_test`) checks the parts of std that rest on vOS:
  files and permissions, symbolic links, directories, threads with `Mutex`, `RwLock`, `Condvar`,
  `Barrier`, channels, scoped threads and parking, thread-local storage, clocks and sleeping,
  child processes with pipes and environment, TCP, UDP and Unix sockets on loopback, randomly
  seeded hash maps, a 64 MiB allocation, panics caught with `catch_unwind` and across threads,
  and 128-bit arithmetic. The `rust` smoke group runs it.

## rustc and cargo on vOS

The image carries Rust 1.100.1 itself, in `/usr`: `rustc` and `cargo`, with std for the
vOS target (`toolchain/build_rustc.sh`, `make RUST_NATIVE=0` leaves them out). Their host is the
vOS target, so `rustc hello.rs` and `cargo build` on vOS make the same static programs that
`vos-cargo` cross-compiles, with `target_vendor = "vos"`.

- **The targets are built into rustc.** `toolchain/rust/rustc-patches` adds
  `riscv64-vos-linux-musl` and `aarch64-vos-linux-musl` to rustc as built-in targets, the same as
  the JSON files, so rustc needs no target file on vOS.
- **Linking** is the system's `cc` (clang), as on Linux: musl's `crt1.o` and `libc.a` and
  compiler-rt from `/usr/lib`. std carries LLVM's libunwind (`llvm-libunwind = "in-tree"`), so no
  `libunwind` is needed apart from it.
- **rustc and cargo themselves** are dynamically linked: rustc loads procedural macros as shared
  libraries, so `librustc_driver` (with LLVM 23 inside) is one, and they use musl's `libc.so` and
  `libc++.so.1`. cargo has the sysroot's OpenSSL and zlib linked in.
- **Building them.** `build_rustc.sh` runs Rust's own build (`x.py dist rustc rust-std cargo`)
  for `VOS_ARCH`'s target as the host: it builds LLVM and a compiler for the machine it runs on,
  then LLVM, rustc, std, and cargo for vOS with them, and installs the release tarballs into
  `build/<arch>/rust-root`, which the image takes as `/usr`. The build directory
  (`build/third_party/rust-1.100.1-build`) is shared between the architectures, so the second one
  reuses the first's compiler. The source comes from static.rust-lang.org, as does the stage 0
  compiler that `x.py` downloads (`RUSTUP_DIST_SERVER` names a mirror for both); its crates are in
  the source archive.
- **Offline.** vOS has no crates.io index of its own: `cargo build --offline` builds crates whose
  dependencies are path dependencies or already in `~/.cargo`. With the network, cargo fetches
  crates as anywhere else.

```bash
rustc -O hello.rs && ./hello
cp -r /usr/share/vos/rust_demo /tmp/rd && cd /tmp/rd && cargo run --offline --release
```

`/usr/share/vos/rust_demo` (`user/apps/rust_demo`) has a build script, a procedural macro, threads,
and a test; the `rustc` smoke group (`python3 tests/smoke.py KERNEL DISK rustc`, with 2 GiB of
memory) builds and tests it.

## fish 4 and terminals

fish 4 asks the terminal for its Primary Device Attributes (`CSI c`) when it starts and at each
prompt, and waits up to 10 s for the answer; without one it prints a warning and stops waiting.
`vterm` answers (as a VT220), and so do tmux and the terminals that SSH and `make run` go through.
The test harnesses (`tests/smoke.py`, `tests/perf.py`, `pty_test`) answer on the console and the
pseudo-terminals they drive. For a terminal that does not, `set -Ux fish_features no-query-term`
turns the queries off.

## Verified (2027-01-01)

Under QEMU (TCG), on both RISC-V 64 and AArch64:

- The `rust` smoke group passes, and `rust_test` passes all 9 checks.
- Every other smoke group (all but `conform` and `journal`) gives the same result with fish 4 as
  with fish 3.7.1 on the same RISC-V image; on AArch64 the same groups pass. Groups that need
  what that build left out (Vim, tmux, htop, gdb, the native LLVM tools, Dropbear) fail with
  either fish.
- In `vterm`, an interactive fish 4 shows its prompt without the 10 s wait and runs what is typed.
- A panic with `RUST_BACKTRACE=1` prints a symbolized backtrace.
- ripgrep 16.0.0, cross-compiled with `vos-cargo`, searches files and directories with several
  threads, and with PCRE2 and its JIT on both architectures: `build_builtins.sh` compiles
  compiler-rt's `__clear_cache()` for RISC-V too (since 2027-01-01), which asks the kernel with
  the `riscv_flush_icache` system call.

## Not done yet

- **Dynamic linking.** The targets allow it, but only static executables have been built.
