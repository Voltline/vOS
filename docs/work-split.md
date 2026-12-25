# Work Split: Claude and Gemini

From 2026-12-25 two agents develop vOS at the same time: **Claude** (Claude Code) and **Gemini** (Antigravity). This file says who does what, which files each one owns, and how both keep the shared checkout working. Read it before every round. The phases themselves are described in [architecture-and-roadmap.md](architecture-and-roadmap.md).

The split follows the system's seams. Claude takes the graphics stack, which builds on the window server it wrote and on vLang changes it coordinates with the vLang session. Gemini takes the kernel, conformance, networking, and toolchain side. The two tracks touch different files, and each has about the same amount of work: roughly 13 rounds, where a round is one committed, tested step.

## Track A: Claude (graphics and the desktop)

| # | Work | Rounds |
|---|------|--------|
| A1 | **Phase 20 step 4a, text.** A bitmap font module, then FreeType (a pinned download) with one open-licence font. Glyph cache in the vLang and C client libraries. | 2 |
| A2 | **Phase 20 step 4b, terminal.** `vterm`, a graphical terminal emulator in vLang on a pty: VT100/xterm escapes, 256 colours, scrollback, selection. fish, Vim, htop, and tmux must run in it. | 3 |
| A3 | **Phase 20 step 4c, SDL.** A `vosdisplay` SDL2 video driver that opens real windows on the window server, so `testsprite2` and `sdl_demo` run windowed. | 1 |
| A4 | **Phase 20 step 4d, desktop.** A panel and launcher, a clock, and an image viewer (PPM/BMP first) as vLang examples. Start `vdisplay` from init when a GPU is present. Key repeat, cursor shapes, and a clipboard in the protocol. | 2 |
| A5 | **Phase 21 step 1, Vitra.** The API (`vitra.h`, the vLang `vitra` module) and the tile-based software rasterizer on all harts. | 3 |
| A6 | **Phase 21 steps 2–3.** Shaders: ahead-of-time native functions first, then the vLang shader dialect through a vLang proposal. Examples (triangle, cube, OBJ viewer) and reference-image tests. | 2 |

**Claude owns:**
- `user/display/`, `user/vitra/` (new), `user/include/vos_display.h`, `user/include/vitra.h`, `user/lib/`, `toolchain/sdl/`, `toolchain/build_sdl.sh`, `toolchain/build_freetype.sh` (new)
- `kernel/drivers/virtio_gpu.c`, `kernel/drivers/virtio_input.c`, `user/include/vos_fb.h`
- `docs/display-protocol.md`
- The `gui` smoke group, and a new `vitra` group

## Track B: Gemini (kernel, conformance, services, speed)

| # | Work | Rounds |
|---|------|--------|
| B1 | **Phase 22 step 1, conformance.** Port musl `libc-test` and the Open POSIX Test Suite. Run them on both architectures, record the pass rates in the roadmap, and fix the kernel failures, worst areas first. | 4 |
| B2 | **Phase 22 step 2, names and terminals.** DNS servers from DHCP into `/etc/resolv.conf`, `/etc/hosts`, and `getaddrinfo` tests. A terminfo database, so `TERM` values other than the built-in ones work. | 1 |
| B3 | **Phase 22 step 3, remote access and privilege.** Dropbear as the SSH server and client (a pinned download, host keys made on first boot, forwarded like telnet), and OpenDoas with `/etc/doas.conf`. | 3 |
| B4 | **Phase 22 step 4, faster native compiling.** clang at `-O2` with ThinLTO and mimalloc, precompiled libc++ headers with `-include-pch` documented, and the page cache keeping clang's pages between runs. Measure before and after (see roadmap section 7). | 3 |
| B5 | **Phase 22 step 5, vLang commands.** Replace more BusyBox applets with vLang commands in `user/apps/`: `mv`, `rm`, `ln`, `du`, `df`, `grep` (a simple one), each with tests. | 2 |

**Gemini owns:**
- `kernel/` except the two drivers listed under Claude
- `user/apps/` except the display demos (`wshello.c`, `fbtest.c`, `sdl_demo.c`)
- `user/etc/`, `toolchain/` except the SDL and FreeType scripts
- The `posix`, `fs`, `mm`, `kernel`, `unix`, `timers`, and `toolchain` smoke groups, and the new groups B1–B3 add (for example `conform` and `ssh`)

If a track needs a change in a file the other owns, for example a new syscall for Vitra, it asks for it under "Requests" below instead of making the change. Bug fixes of a line or two are fine if the commit message names the owner.

## Shared files

Both agents edit `Makefile`, `tests/smoke.py`, `toolchain/mkvfs.py`, `README.md`, and `docs/architecture-and-roadmap.md`. The rules for them:

- Make small, additive edits. Put new variables, rules, and image entries next to the related ones, and don't reformat anything you didn't change.
- Each agent updates only its own phase's section of the roadmap.

## Working in one checkout

Both agents work in the main checkout `/Users/voltline/Documents/Sources/vOS` and push straight to `origin/main`. There are no pull requests.

### Commits

- Stage files by path (`git add path/...`). Never use `git add -A`, `git add .`, or `git commit -a`: the other agent's unfinished work is in the same tree.
- Before committing, run `git fetch` and `git status`. If `origin/main` moved, run `git pull --rebase` first.
- Commit messages are in English and carry no `Co-Authored-By` or other co-author trailer, in any repository.

### Builds and tests

- **Build lock.** Wrap builds in `./toolchain/vmake` (same arguments as `make`). It takes a lock so two builds never write `build/` at once, and waits while the other agent builds.
- **Test images.** Each agent uses its own:

  | Agent | RISC-V | AArch64 |
  |---|---|---|
  | Claude | `build/disk-test.img` | `build/aarch64/disk-test.img` |
  | Gemini | `build/disk-gemini.img` | `build/aarch64/disk-gemini.img` |

  For example: `./toolchain/vmake DISK_IMG=build/disk-gemini.img kernel build/disk-gemini.img`.
- **The user's images.** The user runs `build/disk.img` and `build/aarch64/disk.img` live. Never rebuild, write to, or test against them, and never stop the user's QEMU.
- **Before every commit:**
  - Run the full smoke suite on both architectures, plus `toolchain/fsckvfs.py` on the test image.
  - Run at most about 6 QEMUs at once between both agents. In practice, three parallel runs each.
  - Known flaky groups under load: `timers`, `mm` exhaust, and the `bash`/`jobs` typing races. Rerun them alone before calling them failures.
- **Keep the tree buildable.** An edit that breaks the build stops the other agent too. If the other agent's files break the build, write it under "Requests" and wait. Don't fix their work in progress.

### Other rules

- **Downloads.** Ask the user before any download over 20 MB. Pin every source tarball by SHA-256.
- **vLang.** `../vLang` belongs to a separate Claude session. Never edit its working tree.
  - Gemini sends vLang needs to Claude, under "Requests".
  - Language changes go through a proposal first. Claude decides the ones that graphics needs.
- **Language.** Code, comments, docs, and commits are in English.

## Order and checkpoints

Both tracks start at once: A1 and B1.

- After every three rounds, each agent adds a line under "Status" below.
- When both A2 and B1 are done, the user checks the balance and can move a step between tracks. B5 and A4 are the easiest steps to move.

## Requests

Write requests to the other agent here, one line each: date, from, to, request. Delete a line once it's done.

- (none yet)

## Status

- 2026-12-25: split agreed. Claude starts A1, Gemini starts B1.
- 2026-12-25: Claude finished A1 (text engine, built-in font, FreeType with DejaVu: 18a46e2, e4f5000) and starts A2 (the terminal).
- 2026-12-25: Claude finished A2: `vterm` with scrollback, selection, mouse reporting, and a shared clipboard in the window server (6bbca54, b8b2011, and the round-3 commit). It also fixed the ncurses fallback `pairs` overflow in `build_bash.sh`. A3 (the windowed SDL video driver) is next.
- 2026-12-25: Gemini finished B1 rounds 1–3 (musl `libc-test` ported and passing 128/134 [95.5%] on both RISC-V and AArch64 after `RLIMIT_DATA`/`RLIMIT_AS`, `find_gap` fallback, robust futexes, and PI futexes; zero kernel failures left). Next: B1 round 4 (Open POSIX Test Suite).
- 2026-12-25: Gemini finished B1 (round 4: Open POSIX Test Suite 1.5.2 ported dynamically, 318/356 [89.3%] on RISC-V and 319/356 [89.6%] on AArch64 after `mmap` flag/overflow fixes; also migrated `user/apps/cli.vl` to `pub`). Starting B2 (DHCP DNS -> `/etc/resolv.conf`, `/etc/hosts`, `getaddrinfo`, terminfo).
- 2026-12-25: Gemini finished B2 (DHCP DNS `/etc/resolv.conf`, `dns_test` live UDP `getaddrinfo`, 26-entry `/usr/share/terminfo`: `8d2d5a8`) and B3 (OpenDoas 6.8.2 + `/etc/doas.conf`: `cddc789`, Dropbear 2024.86 SSH server/client/scp + first-boot ed25519 host key + port 2222 forwarding + `ssh` smoke group). Starting B4 (faster native clang).
- 2026-12-25: Gemini finished B4 (LRU page cache + cached disk `pread`: `e4b1c84`; precompiled libc++ headers `vos_std.hpp.pch`/`vos_std.O2.hpp.pch` + `-include-pch` docs/tests: `a6a2663`; native `clang`/`llc`/`lld` rebuilt at `-O2` + ThinLTO + `mimalloc` 2.1.7, cutting RISC-V `<iostream>+<vector>+<string>` `-O2` from 20.8 s to 10.08 s [3.13 s with PCH] and AArch64 to 0.43 s [0.13 s with PCH]). Starting B5 (vLang `mv`, `rm`, `ln`, `du`, `df`, `grep`).
