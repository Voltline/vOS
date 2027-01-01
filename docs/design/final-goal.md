# The Final Goal: vOS 1.0

vOS, vLang, Vitra and Visor are not meant to be iterated forever. This document sets the point at which the system is finished (decided with the user on 2026-12-28) and the phases that lead there.

## The goal

vOS is done when four programs run on it and are pleasant to use every day:

1. **A Betterfly client**, written in vLang with Visor. Betterfly2 is the user's instant-messaging service (Go microservices, WebSocket and Protobuf).
2. **A Vime input method**, written in vLang with Visor. Vime is the user's offline Chinese, Japanese, Korean and English input method, and Vime Engine is the engine its iOS and Android clients share.
3. **Chromium**, cross-compiled for vOS.
4. **VSCodium**, cross-compiled for vOS.

"Runs" is not enough. Each program has to be usable, as the acceptance lists below define.

### Decisions

- **Built elsewhere, run on vOS.** Chromium and VSCodium are cross-compiled on a host (the Mac, or the remote Linux machine) and installed into the disk image. vOS does not have to build them itself (see "What we will not do").
- **Memory is not a constraint.** QEMU gets as much memory as the programs need (several GiB for Chromium). vOS must work with it, but nobody has to squeeze the programs into 512 MiB.
- **The Betterfly client has no voice or video calls.** Everything else Betterfly offers is in scope.
- **Python comes first.** CPython on vOS is the first milestone after Phase 31. It brings in most of the base libraries that the four programs need too, and it makes test harnesses, tooling and later ports simpler.

### What we will not do

**Build Chromium or VSCodium on vOS itself.** We could get there in the end, but not with enough confidence to make it a goal. It would take all of these:

- A whole Linux-class developer system running natively: Python, Node.js (Chromium's build runs it), and Rust (Chromium now needs it).
- A kernel that scales to a build of that size: tens of cores, tens of GiB of memory, more than 100 GiB of disk, and hundreds of thousands of source files. vOS has never been tested at that scale. For one, the dentry cache holds 1024 entries.
- A build loop of several hours under HVF. Every bug it finds takes hours to reproduce.
- None of this would make the desktop better to use.

We still prove that vOS can build software with smaller jobs, which it already partly does with clang and vlangc. CPython, vLang and Vime's C++ dependencies should build on vOS.

## Where we start (2026-12-28)

**Already in place:**

- **Linux interface:**
  - The system call numbers are Linux's generic ones, as on aarch64 and riscv64 Linux.
  - musl, statically linked and as `ld-musl` shared libraries.
  - libc++, and native `clang`/`lld`.
  - futexes, `mmap`, `io_uring`, signals, ptrace and job control.
- **Networking:** TCP/IP with DHCP and DNS, and SSH.
- **Desktop:** HiDPI, Visor, Vitra and the Virgl GPU driver.

So most Linux programs that build against musl, and that do not need a library we lack, port with small changes.

**Missing:**

- A TLS library, zlib, the image codecs, HarfBuzz, fontconfig, ICU and CJK fonts.
- Python, Node.js, Rust and Swift.
- An input method protocol in the window server.
- Hardware-accelerated OpenGL ES for ported programs (Vitra is our own API).

## The phases

Phase 31 (graphics performance, [graphics-performance.md](graphics-performance.md)) comes first: "usable" assumes a desktop that does not stutter. The phase numbers below follow it. The order puts the shared foundations first and the largest risk, Chromium, after the programs that prove our own stack.

### Phase 32: Python and the base libraries

- **Libraries:** zlib, xz, bzip2, OpenSSL 3, libffi, SQLite and expat, cross-compiled like the existing ports.
- **CPython:**
  - CPython 3.13, statically linked first, then with extension modules as shared libraries.
  - `pip` installing pure-Python packages.
  - A CA certificate store at `/etc/ssl/certs`, and a correct wall clock for certificate dates.
- **Acceptance:**
  - Most of CPython's own test suite passes. The failures are listed and explained.
  - `python3 -m http.server` works, and `urllib` fetches an HTTPS page.
  - Our smoke and perf harnesses can run parts of themselves inside the guest.

### Phase 33: Text and images

- **Images:** libpng, libjpeg-turbo and libwebp.
- **Text:**
  - FreeType with HarfBuzz shaping, fontconfig and ICU.
  - CJK fonts (Noto Sans CJK or Source Han Sans; a large download, so it is asked for first).
  - Font fallback in `text.vl`, so that vLang programs show Chinese, Japanese and Korean.
- **Acceptance:** vterm, vedit and Visor labels show mixed CJK and Latin text, shaped and with correct fallback, at 1x and 2x.
- **Status (2026-12-28): done.** Images: libpng 1.6.44, libjpeg-turbo 3.1.0, libwebp 1.5.0 behind `vd_image.c` and `image.vl`. Text: FreeType 2.13.3 (now `-fPIC`), HarfBuzz 10.2.0 shaping in `vd_font_file.c`, fallback runs to Noto Sans CJK SC Regular (one weight, 16 MB, `/usr/share/fonts/noto-cjk`) and DejaVu Sans, opened lazily; fontconfig 2.15.0 and ICU 76.1 are built into the sysroot (static, `-fPIC`) with `/etc/fonts/fonts.conf`, for later ports such as Chromium, but vOS's own programs do not use them. `text_test` in the `core` smoke group checks widths and drawing of mixed text at 1x and 2x sizes in Inter and JetBrains Mono. The disk image grew to 768 MiB and 16384 inodes. Later the same day the fonts changed (Lucid): Source Sans 3, HarmonyOS Sans SC in three weights (so bold CJK is done) or LXGW Neo XiHei, and Noto Sans Mono or Inconsolata; Noto Sans CJK, Inter and JetBrains Mono are gone. Not yet: vertical text and the input method (Phase 34).

### Phase 34: An input method framework and Vime

- **Status (2026-12-29): in progress.** Done: the protocol (text input, preedit, commit, delete-surrounding, the candidate role, input-source status and switching), the clients (Visor text fields, vedit, vterm, the C library), fcitx5 5.1.12 built statically with libuv (no D-Bus, X11, Wayland or xkbcommon), the vOS frontend addon and the Lucid candidate window, the Keyboard pane's input sources, the menu bar switcher, and vsession starting fcitx5 in each session. Korean through fcitx5-hangul over libhangul. Chinese full pinyin through fcitx5-rime over librime 1.13.1, with the dictionaries compiled at build time. Next: Vime for Japanese. See [input-methods.md](../input-methods.md).

- **Window server protocol:**
  - Text-input requests from the focused client: enable and disable, the text around the cursor, and the cursor rectangle.
  - Events for the input method: preedit with its cursor, commit, and delete the text around the cursor.
  - A candidate window role placed at the cursor.
- **Clients:** Visor's text fields, vterm and vedit support the protocol.
- **Framework: fcitx5** (decided 2026-12-28), so that Vime on vOS and Vime on Linux are the same engine.
  - Port fcitx5's core (libFcitx5Core, Utils and Config) to vOS. Built as it turned out: static, with the addons linked into the server.
  - A vOS frontend addon, in C++. It speaks the window server's text-input protocol above, in place of fcitx5's Wayland, X11 and D-Bus frontends.
  - The candidate window and the Settings pane stay vOS's own, drawn with Visor. The addon passes candidates and the input panel's state to them. fcitx5's classic UI is not ported.
  - To check at the start: fcitx5's event loop (sd-event or libuv; libuv is the one to use), whether it can be built without D-Bus, and its other dependencies (fmt, json-c, libxkbcommon and expat).
- **Engine, in two steps:**
  1. Chinese through fcitx5-rime, the existing fcitx5 addon over librime. librime's dependencies are boost, leveldb, marisa, OpenCC and yaml-cpp, all C++.
  2. Then the whole Vime Engine as an fcitx5 engine addon over its C interface (VimeABI), with azooKey for Japanese. The same addon builds on Linux, which gives a Linux Vime. This needs Swift's static musl SDK ported to vOS. If that port turns out too large, the Japanese and Korean sessions get a C++ or vLang path instead. VimeML models run on the C++ NEON runtime from the Android client.
- **Settings:** a Settings pane for input sources, and a menu bar switcher.
- **Acceptance:**
  - Full pinyin with sentence input, romaji to kana-kanji, and Korean, in every first-party text field. No nine-key: it is a phone layout (decided 2026-12-29).
  - Candidates by the cursor, learning that persists, and no visible delay when typing.

### Phase 35: Network programming in vLang

- **Networking:** TLS (OpenSSL) in vLang's standard library, an HTTP/1.1 client, and WebSocket.
- **Protobuf:** a `protoc` plugin that generates vLang.
- **Desktop:** notifications in vshell.
- **Acceptance:** a vLang program talks to a Betterfly2 server over TLS and WebSocket with the generated Protobuf types.
- **Status (2026-12-28): done.** vLang (vLang 984ce17 and later) has these built-in modules:
  - `tls`: TLS 1.2 and 1.3 over OpenSSL 3, with CA and host name checks, ALPN, a server name override, and timeouts.
  - `http`: an HTTP/1.1 client.
  - `websocket`: ws:// and wss:// clients, with fragments, automatic pongs, subprotocols, and 64-bit lengths.
  - `protobuf`: the binary format.

  `protoc-gen-vlang` generates a class for each message and an enum for each enum. It handles oneofs, maps, packed repeated fields, `optional`, and imports across files. It checks against protoc in both directions, and it compiles all 15 of Betterfly2's protos (14,600 lines).

  Notifications: display request `NOTIFY` and the `ROLE_NOTIFICATION` banner in vshell, plus the `vnotify` command (docs/display-protocol.md).

  The `python` smoke group runs `ws_test` (wss and Protobuf against serve.py in the guest). The `gui` group checks a `vnotify` banner.

  Acceptance: `bf2_client` (built with `BF2_PROTO_DIR`, docs/networking.md) ran in vOS under QEMU against a Betterfly2 server on the host. Over TLS 1.3 and WebSocket it signed up, logged in, and fetched its user info with the JWT, all through the generated types.

### Phase 36: The Betterfly client

- **Messaging:** login, one-to-one and group chats, broadcast channels and their discussions, pinned conversations, mute, and quoted replies.
- **Media:** images and files, through RustFS presigned uploads and downloads.
- **Sync and notifications:** message sync across devices, and notifications.
- **Out of scope:** voice and video calls. Moments are a web page, so they open in Chromium once it runs.
- **Acceptance:** the user can use it for a day of real conversations against the production or staging server.
- **Status:** the client is kept in a private repository, as Betterfly's clients always are; vOS has only the `BETTERFLY_DIR` hook ([networking.md](../networking.md)). Round 1 is done: sign-in, sync, one-to-one chat with acks, retries and recall, friend requests, contacts, light and dark.

### Phases 37 to 39: Chromium

1. **Phase 37, build.**
   - A GN toolchain and sysroot for vOS, following Alpine's musl patches (Chromium runs on musl there).
   - One pinned Chromium release, kept for the rest of the project.
   - `content_shell` running headless with software rendering.
2. **Phase 38, a vOS Ozone platform.**
   - Windows, input, clipboard, cursors, drag and drop, and HiDPI.
   - The Phase 34 input method protocol.
   - SwiftShader for rendering.
   - The full browser opens windows on the vOS desktop.
3. **Phase 39, make it good.**
   - GPU rendering: Mesa's virgl driver for EGL and OpenGL ES, under ANGLE.
   - Audio, and video through Chromium's FFmpeg.
   - The sandbox: off at first, then rebuilt on Capsicum.
   - Performance work, measured with the Phase 31 tools.
- **Acceptance:**
  - Everyday sites work: search, documentation, GitHub, video playback, and Betterfly's Moments page.
  - Scrolling and typing are smooth.
  - Chinese and Japanese input work through Vime.
  - Browsing for an hour does not crash.

### Phase 40: Node.js, Electron and VSCodium

- **Ports:**
  - Node.js (libuv already maps onto epoll and the other Linux interfaces we have).
  - Electron on top of the Phase 37 to 39 Chromium.
  - VSCodium's native modules: node-pty, and ripgrep. ripgrep needs a Rust target for vOS; Phase 29's first item added one, and ripgrep 16 cross-compiles and runs (its PCRE2 JIT on AArch64 only so far).
- **Acceptance:**
  - Open a folder, edit, search across files, use the integrated terminal and git.
  - Install extensions from Open VSX.
  - A vLang extension that uses the vLang LSP.

### Closing

When all four acceptance lists pass, vOS is 1.0. After that, work is maintenance and fixes found in daily use. The Phase 29 items that the four programs do not need are dropped, unless they become needed by then. The rest of Phase 30 is finished after Phase 31, trimmed to what daily use needs.

## Risks

- **Chromium's size:**
  - The source is tens of GiB and the patches are many. One pinned release, and a build on the remote Linux machine, keep this manageable.
  - The source download is far above the usual budget, so it is asked for when Phase 37 starts.
- **Linux interface gaps that only Chromium and Node.js find,** such as `memfd` sealing, `eventfd`, `inotify`, `/proc` details, `seccomp` and `prctl`. Expect a stream of kernel fixes in Phases 37 to 40.
- **The GPU path.** Mesa's virgl driver on vOS is new work. SwiftShader stays the fallback, so the browser is usable without it, only slower.
- **Swift on vOS** for the full Vime Engine. The librime path keeps Chinese input independent of it.
