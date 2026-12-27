# mimalloc in vOS

vOS programs allocate with musl's `mallocng` unless they link mimalloc 2.1.7
(`toolchain/build_mimalloc.sh`, a single object built from mimalloc's `static.c`, with 64 MiB
arenas instead of 1 GiB so that it fits a 512 MiB guest). mimalloc keeps per-thread free lists
and caches large blocks instead of returning them to the kernel at once, which suits programs
that allocate many small objects (compilers) and is no help to short programs.

## Choosing it

- **Per program, cross-built:** `VOS_MALLOC=mimalloc` makes `toolchain/vos-cc` and `vos-cxx`
  link `mimalloc.o` before everything else, so its `malloc` family replaces musl's. The
  Makefile does this for the programs in `MIMALLOC_PROGRAMS`, by default the native `vlangc`
  (clang, llc and ld.lld link it in their own build, Phase 22).
- **System-wide, cross-built:** `make MALLOC=mimalloc` sets `VOS_MALLOC` for every first-party
  C and C++ program. Programs are linked statically, so it takes a relink (`make -B`) after the
  setting changes.
- **On vOS:** the image carries `/usr/lib/libmimalloc.a` and `/usr/lib/libmimalloc.so`.
  `cc -static prog.c -lmimalloc` and `cc prog.c -lmimalloc` (dynamically linked, the default of
  vOS's clang) both use it; a dynamically linked program that was not built with it runs on it
  with `LD_PRELOAD=/usr/lib/libmimalloc.so`.

## Measured

2026-12-27, three runs each, the first run of a series dropped (cold page cache); AArch64
under HVF on an Apple Silicon host, RISC-V under TCG on a 20-core x86 host:

| Workload | AArch64 musl | AArch64 mimalloc | RISC-V musl | RISC-V mimalloc |
|---|---:|---:|---:|---:|
| native `vlangc` compiling `find.vl` (550 lines, with `cli.vl`) | 0.15–0.16 s | 0.14–0.17 s | 1.62–1.66 s | 1.61–1.65 s |
| native `vlangc -emit-ir` of `vprefs.vl` (Visor, display and Vitra modules) | 0.33–0.38 s | 0.12–0.17 s | 1.44 s | 1.00–1.03 s |
| `vitra_test` (software renderer) | 0.025–0.031 s | 0.029–0.038 s | 0.17–0.21 s | 0.20–0.21 s |

Compiling `find.vl` is mostly code generation and linking, which allocate little. The compiler's
front end, which builds and walks large ASTs, is 1.4 (RISC-V) to 2.5 (AArch64) times faster on
the larger program, so `vlangc` links mimalloc by default. Vitra reuses its frame buffers (Phase
27), so it allocates little per frame and its short test only pays for mimalloc's start-up:
Vitra stays on musl's allocator. vLang programs use the vLang runtime's own slab allocator
for small objects (Phase 28 P1) whichever `malloc` is underneath.
