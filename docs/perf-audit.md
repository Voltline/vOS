# vOS System-Wide Performance & Memory Audit

**Date:** 2026-12-26  
**Scope:** Two-wave read-only, code-verified audit across `vOS` (kernel, drivers, IPC, display server, desktop apps, Vitra 3D, toolchain) and `vLang` (compiler codegen and runtime).  
**Observed Baseline:** AArch64 HVF (`2880×1800`, 2x HiDPI) live measurements via `vmon` showed ~50–60% total CPU spikes (single-core saturation on `CPU 0`) while dragging `Activity Monitor`, plus high idle RSS (`vdisplay` 159.7 MiB, `vgreeter` 52.7 MiB while hidden).

---

## Top-10 High-ROI Optimization Roadmap

| Rank | Area | Finding | Expected Impact |
| :--- | :--- | :--- | :--- |
| **1** | `vLang` codegen | `vector<T>[i]` lowers to opaque external C calls (`vlang_vector_get`/`set` + `memcpy`), blocking inlining, LICM, and SIMD across every pixel loop. | Large speedup across `vdisplay`, `paint.vl`, and all vLang apps. |
| **2** | `virtio_gpu.c` | Control queue IRQ disabled; spin-waits under IRQ-disabled `gpu_lock` even when `VOSFB_FLUSH_ASYNC` is passed. | Eliminates CPU spin spikes and IRQ stalls during flush/cursor/mode changes. |
| **3** | `vdisplay.vl` | Unmerged overlapping `DRAG_MOVE` damage rects (6×–12× overdraw/frame) + opposite-corner bounding-box `VOSFB_FLUSH`. | Cuts window-drag CPU and host transfer bandwidth dramatically. |
| **4** | `vma.c` / `asid.c` | New `*pte == 0 → valid` mappings broadcast full-ASID cross-hart TLB shootdown IPIs (up to 16× per `fault_file`). | Major multicore fault/startup speedup; eliminates IPI storms. |
| **5** | `vma.c` | `promote_huge_pte()` promotes 2 MiB pages at just 12.5% occupancy (64/512 pages), inflating sparse RSS up to 1.75 MiB per region. | Immediate RSS reduction across desktop and compiler processes. |
| **6** | `vdisplay.vl` / `display.vl` | 5-copy pixel pipeline (`Canvas → win.canvas → shared → win.pixels → back → screen`), unbatched IPC syscalls, per-message 4 KiB allocs, single-buffer stalls. | Lower frame latency and memory bandwidth across all GUI apps. |
| **7** | `vgreeter.vl` / `vdisplay.vl` | Hidden `vgreeter` retains 2880×1800 buffers (~73 MiB total with server copy) and repaints every minute; `old_wallpaper` (20.7 MiB) never freed. | ~90+ MiB immediate RAM savings on the desktop. |
| **8** | `virgl.c` | Unconditional `VOSGPU_WAIT_FENCE` on every `cmd_flush()` + unconditional full-FB `readback_tex()` every pass + full state re-emit per draw. | Unlocks CPU/GPU overlap and higher Virgl frame rates. |
| **9** | `vd_text.c` | `lin_to_srgb()` runs an 8-iteration binary search per channel (**24 iterations/pixel**) inside the glyph blending inner loop. | Direct speedup for all UI and terminal text rendering. |
| **10** | `vmm.c` / `syscall.c` | Byte-by-byte `copy_str_from_user()` and `execve` `copy_strings()` perform a 3-level PT walk per byte; `sys_clock_gettime()` acquires global `proc_lock`. | Faster `openat`/`stat`/`execve` and lockless clocks. |

---

## 1. vLang Compiler, Runtime & Toolchain

### High Priority

1. **`vector<T>[i]` compiles to opaque external C runtime calls (`vLang/src/codegen_utils.cpp:2234-2263`, `vLang/src/ast_expr.cpp:434`, `vLang/runtime/vlang_vector.c:130-152`, `toolchain/vlang-vos:60-61`)**
   - Every element access emits `call @vlang_vector_get(vec, idx)` or `call @vlang_vector_set(vec, idx, &val)` in precompiled `libvlangrt.a` (no `-flto`).
   - Pixel inner loops in `vdisplay.vl` (`back`, `wallpaper`, `old_wallpaper`, `win.pixels`, `shadow_alpha`, `corner_cover`) pay call overhead, bounds check, pointer/elem-size indirection, stack spill, drop-hook check, and `memcpy` per pixel. LLVM `-O2` cannot hoist invariants or auto-vectorize.
   - **Fix:** Emit inline GEP + bounds check in `vlangc` for plain value-type `vector<T>` (`!ownsResource(elem)`), or borrow a `span<T>` outside hot loops; evaluate `-flto=thin` for `libvlangrt.a`.

2. **Unconditional `memset(0)` and 3 global atomic RMWs per allocation (`vLang/runtime/vlang_rc.c:21-27, 95-110`, `vlang_rt.h:14-15`)**
   - `vlang__mem_alloc()` zeroes every allocation even when callers immediately overwrite with `memcpy` (`vlang_string_new`, `vlang_string_concat`, `vlang_vector_from_span`, `own_buffer`).
   - `vlang_alloc()` and `vlang__free_object()` each perform 3 global atomic `RT_ADD`s (`live_objects`, `live_bytes`, `total_allocs`/`total_freed`), bouncing cache lines across threads.
   - **Fix:** Add `vlang__mem_alloc_uninit()`; move allocation stats to thread-local counters or disable in release builds.

3. **Full atomic ARC on unshared objects (`vLang/runtime/vlang_rc.c:114-174`, `vlang_string.c:55-60`)**
   - Every `vlang_retain`/`vlang_release` executes atomic RMWs and acquire loads of `flags`/`strong`; `vlang_string_append` checks `unique()` via an atomic acquire load on every `+=`.
   - **Fix:** Non-atomic RC fast path for thread-local/unshared objects; borrow inference for read-only parameters.

### Medium / Low Priority

4. **Missing `-flto` and limited `-msimd` (`toolchain/vlang-vos:13-29`, `toolchain/vos-cc:50-61`, `Makefile:503-512`)**
   - `libvlangrt.a`, `libvosdisplay.a`, and `libc.a` compile at `-O2` without `-flto`. Only AArch64 Vitra and `simd_test` pass `-msimd` (RISC-V Vitra intentionally omits RVV due to QEMU TCG overhead).
   - `libvitra.a` (`Makefile:512`) passes `-fPIC` even for static executables solely for `user_vitra_vsl_test.elf`.

5. **`span<T>[i]` missing branch weights (`vLang/src/ast_expr.cpp:435-449`)**
   - Unlike `emitIntDivision` (`codegen_utils.cpp:2276`), `span.oob` / `subspan.oob` emit no `createBranchWeights(1, 1 << 20)`.

6. **`vlang_map` allocation & hashing overhead (`vLang/runtime/vlang_map.c:29-38, 68-79, 210-222`)**
   - `alloc_table()` performs 3 separate allocations (`keys`, `vals`, `states`); `hash_key()` uses byte-by-byte FNV-1a even for integer keys; `vlang_map_keys()` calls `vlang_vector_push` per key (atomic refcount check each).

---

## 2. Kernel: Drivers & Hardware I/O

### High Priority

1. **`virtio_gpu.c` disables control IRQ and spin-waits with IRQs disabled (`kernel/drivers/virtio_gpu.c:236-247, 296-301, 417, 455-485, 611-613, 653-749`)**
   - `ctrlq.avail[0] = 1` disables interrupts; `gpu_lock` is an IRQ-disabling spinlock held across `while (!sync_done) reap_locked()` and `while (flush_inflight > 0) reap_locked()`.
   - **`VOSFB_FLUSH` (`L732-749`) still calls `wait_frames_locked()` even when `VOSFB_FLUSH_ASYNC` is set.** `FBIOPUT_VSCREENINFO` (`L653-661`) holds `gpu_lock` while `memset`-ing the full 37 MiB VRAM (`L426`) and running 5 synchronous commands. `VOSFB_CURSOR_IMAGE` (`L690-713`) allocates 16 KiB+, copies under lock, and busy-waits.
   - **Fix:** Convert to interrupt + `mutex` + `proc_sleep` (like `virtio_blk.c`), use multiple descriptor slots for true async flush, and move `memset` outside the lock.

2. **`virtio_net.c` & `net.c`: IRQ-disabled TX spin-wait, single TX slot, 3–4 copies, 2-byte checksum (`kernel/drivers/virtio_net.c:48, 105, 250-278, 315`, `kernel/net/net.c:286-331, 695-751, 1013-1039`)**
   - `virtio_net_send()` holds `net_dev_lock` (IRQs off) and spins with `arch_io_mb()` (`dsb sy` / `fence iorw, iorw`) on a single static `tx_bounce` descriptor (`NET_VQ_SIZE = 16U`).
   - `virtio_net_recv()` rings `REG_QUEUE_NOTIFY` per packet instead of batching across `net_poll()`'s 8-frame budget.
   - `tcp_send_raw()` `kmalloc`s a `struct tx_frame` per segment, resulting in 3–4 copies + 1 heap alloc/free per TCP segment; `inet_checksum()`/`tcp_udp_checksum()` sum 2 bytes at a time.
   - `net_timer_tick()` (`L1013-1039`) scans all slots `0..net_high_water` (up to 1024).
   - **Fix:** Multi-slot async TX, batched RX doorbell, larger queue (64–128), `dmb ishst`/`dmb ishld` for RAM rings, 64-bit word-accumulated checksums, pooled TX frames, intrusive timed-socket list.

### Medium / Low Priority

3. **Byte-by-byte `tty`/`pty` copies, halved PTY buffer, 4 KiB pipe, and latent bug (`kernel/drivers/tty.c:64-91, 557-567, 596, 611`, `pty.c:55-59, 86`, `pipe.c:11, 169-195`)**
   - `ptm_read()`, `out_bytes()` (even when `!OPOST`), and `tty_read()` copy byte-by-byte with modulo.
   - `tty.c:596` halves the 8 KiB PTY buffer to 4 KiB usable even when `!(OPOST | ONLCR)`.
   - `ptm_write()` (`L86`) calls `proc_wakeup_io(&t->in_queue)` even when `n == 0`.
   - `PIPE_SIZE` is only 4 KiB (`pipe.c:11`) and `pipe_write()` calls `proc_wakeup_io(pb)` inside the loop while holding `pb->lock`.
   - **Latent bug spotted (`tty.c:611`):** console UART loop calls `out_bytes(t, s, chunk)` instead of `out_bytes(t, s + n, chunk)`.

4. **`virtio_snd.c` small buffer and IRQ-disabled control wait (`kernel/drivers/virtio_snd.c:57-58, 236-238`)**
   - Total TX buffer is only `4 × 4096 = 16 KiB` (~85 ms at 48 kHz S16LE stereo); `ctrl_cmd_locked()` spins with `snd_lock` held (IRQs off).

5. **`virtio_gpu.c:426` upfront 37 MiB VRAM reservation**
   - Always allocates contiguous `3840×2400×4` bytes even on small-memory or 1280×800 guests.

---

## 3. Kernel: Memory Management, Traps, Syscalls, IPC & FS

### High Priority

1. **Unnecessary cross-hart TLB shootdown IPIs on new mappings (`kernel/mm/vma.c:309-360, 576-588, 634-650, 799-801`, `asid.c:248-273`, `smp.c:66-93`, `aarch64/platform.c:64-74`)**
   - `set_pte()` calls `vmm_asid_flush()` on every PTE write including `*pte == 0 → valid`. With `FAULT_AROUND = 16`, a single file fault can send up to 16 full-ASID cross-hart shootdowns.
   - `struct mm` has no `cpu_mask`, so IPIs hit every online hart. AArch64 also issues redundant local `tlbi aside1` before inner-shareable `tlbi aside1is`.
   - **Fix:** Skip cross-hart shootdowns for `0 → valid` transitions; batch flushes at the end of `fault_file()`; add per-`mm` `cpu_mask`; drop local `tlbi aside1` when calling `tlbi aside1is`.

2. **Byte-by-byte `copy_str_from_user()` and `execve` `copy_strings()` (`kernel/mm/vmm.c:267-281`, `kernel/core/syscall.c:1825-1834`)**
   - Every character performs a full 3-level page-table walk via `user_page()` → `vmm_translate()` (~2,000–4,000 PT walks per `execve`).
   - **Fix:** Translate once per page and scan/copy up to the page boundary with `memchr`/`memcpy`.

3. **`sys_clock_gettime()` acquires global `proc_lock` + `arch_time()` runs `isb` (`kernel/proc/timer.c:181-194`, `kernel/arch/aarch64/arch_impl.h:126-131`)**
   - `CLOCK_MONOTONIC` and `CLOCK_REALTIME` lock `proc_lock` on every call; `arch_time()` emits `isb; mrs cntvct_el0`.
   - **Fix:** Drop `proc_lock` for monotonic/realtime clocks (atomic offset); provide a minimal read-only vDSO page (`cntvct_el0` is already enabled in EL0 via `cntkctl_el1 = 2`).

4. **Per-call `kmalloc`/`kfree` on hot syscalls (`kernel/core/syscall.c:18, 936-995, 1103, 1264, 1627-1648, 1674, 1735`)**
   - `read`/`write` allocate per call (capped at 4 KiB); `epoll_wait` allocates up to 16 KiB and copies 16 bytes at a time per event; `ppoll` and `pselect6` allocate on every call.
   - **Fix:** Use small stack buffers (256–512 B for I/O, 16–32 entries for `epoll_wait`/`ppoll`); pack `epoll_event`s and issue one `copy_to_user()`; raise `SYS_IO_BUF_MAX` for regular files.

5. **`unix.c` + `socket.c`: global `unix_lock`, 4 copies per message, and `unix_gc` (`kernel/net/unix.c:60, 485-496, 559-586, 795-797`, `socket.c:280, 321, 434, 486, 566`)**
   - Critical for `vdisplay` IPC: global `unix_lock` held during `memcpy`, 4 copies + 4–5 `kmalloc`/`kfree` per ≥512 B message, and `unix_gc` scans all sockets with two Shell sorts on closing referenced fds whenever `queued_files > 0`.
   - **Fix:** Per-socket locks, direct user↔`unix_msg` copy, stack buffers for small `iov`/`ctl`/`files`, and defer/scope `unix_gc` to Unix socket closes.

6. **`sched.c` global `poll_generation` thundering herd & `proc_lock` scope (`kernel/proc/sched.c:11, 814-827, 1185-1380`)**
   - `sched_wakeup_io_locked()` wakes every waiter on global `poll_generation`; `virtio_blk.c:132,134` calls `proc_wakeup_io()` for internal bio completions.
   - `proc_futex_*` performs user-memory access and `for_each_proc` (`pi_boost_owner_locked`) under `proc_lock`.

### Medium / Low Priority

7. **`promote_huge_pte()` threshold, O(N²) reclaim, and `mm->lock` across I/O (`kernel/mm/vma.c:256-306, 369-378, 788-793, 1213-1297`)**
   - Promotes a 2 MiB huge page at just 64/512 pages (12.5%), inflating sparse RSS up to 1.75 MiB per 2 MiB region.
   - `next_unlocked_mm` rescans `all_mms` from head on every loop step (O(N²)); `find_vma` is linear; `mm->lock` is held across disk I/O.

8. **`pmm.c` & `kheap.c`: global locks, unconditional zeroing, 512× unlock on huge free (`kernel/mm/pmm.c:24, 119-140, 258-277`, `kheap.c:36, 118, 211`)**
   - Add `alloc_pages_try_unzeroed()` for file-read/CoW paths; batch `free_pages()` under one lock; add per-CPU small-object cache to `kheap`.

9. **Eager FP/NEON & RVV context switch (`kernel/proc/sched.c:622-635`, `kernel/arch/riscv64/cpu.c:155-225`, `aarch64/cpu.c:195-232`)**
   - FP/NEON saved/restored unconditionally on every non-idle switch; RVV saved/restored forever once used without checking `SSTATUS_VS_DIRTY`.

10. **`procfs.c` 8 KiB allocs & O(N²) scans (`kernel/fs/procfs.c:186-205, 427-468, 493, 529, 591, 714-732, 892-913`)**
    - Every `proc_read` allocates 8 KiB; `state_letter()`, `root_getdents64()`, and `task_getdents64()` scan `for_each_proc` in O(N²) under `proc_lock`.

11. **`vfs.c` & `vfs_disk.c`: `/proc/meminfo` full scan, flat cache arrays, blocking `disk_lock` (`kernel/fs/vfs.c:247-290, 501-530, 668-687, 790-801`, `vfs_disk.c:34-68, 190-234, 411-520`)**
    - `vfs_page_cache_reclaimable()` scans all cached files' slots under IRQ-off `page_cache_lock`; `dcache` eviction scans all 1024 entries linearly; `vfs_disk_commit()` holds `disk_lock` across synchronous `blk_flush()` calls; `pick_victim()` triggers synchronous `journal_checkpoint()`.

12. **Minor kernel items:**
    - Global `ep_lock`/`rd_lock` and linear `find_item_locked()` (`kernel/fs/epoll.c:69, 72, 289-297`).
    - `proc_group->lock` on every FD syscall (`kernel/proc/proc.c:332-366`).
    - AArch64 trap entry reads `mdscr_el1`/`esr_el1`/`far_el1` and saves `tpidr_el0` unnecessarily (`kernel/arch/aarch64/entry.c:49-50, 77, 114-126, 200-201`).
    - Bit-by-bit `select_scan()` (`syscall.c:1707-1725`), linear `avg_vruntime()` (`sched.c:120-154`), `asid_lock` on switch (`asid.c:208-246`), eager `get_exec_args()` (`syscall.c:1849`), 10 ms `proc_reap_locked()` scan (`sched.c:697-725`).

---

## 4. Userspace Display Server, IPC, Text & Desktop Apps

### High Priority

1. **Unmerged overlapping `DRAG_MOVE` damage rects (`user/display/vdisplay.vl:1639-1650, 1840-1851, 1901-1925`)**
   - Multiple evdev motion events per 16 ms frame push 6–12 overlapping ~`1560×1140` px bounds into `this.damage`; `add_damage` only drops rects fully covered by `d.covers(c)`. Single-frame overdraw hits 6×–12×.
   - **Fix:** Coalesce/split overlapping damage rects before `compose()`, or track `drag_prev_bounds` once per frame.

2. **4-to-5-copy pixel pipeline & unbatched IPC (`user/display/display.vl:167-168, 317-353`, `vdisplay.vl:793-805, 1214-1231, 1966-1972, 2459-2470`, `proto.vl:131-155`)**
   - Path: `Canvas.px → win.canvas → shared memfd → vdisplay win.pixels → back → screen` (up to 5 copies).
   - `present()` sends 3+*N* separate `SOCK_SEQPACKET` syscalls (`ATTACH`, each `DAMAGE`, `FRAME`, `COMMIT`); `client_readable()` reads only 1 message per `epoll_wait` wakeup and allocates fresh 4 KiB buffers every packet.
   - Single-buffer `busy` flag causes frame drops / stalls waiting for `BUFFER_RELEASE` (also stalls SDL in `toolchain/sdl/SDL_vosdisplayvideo.c:236-243`).

3. **Liquid Glass & compositor hot paths (`user/display/vdisplay.vl:597-605, 1945-1953, 1974-1979, 2038-2065, 2148-2171, 2211-2216, 2349-2361, 2500-2525`)**
   - `draw_shadow()` scans every pixel in the 44 px halo per frame (cache a 9-slice shadow mask).
   - `frost()` allocates `orig` and 3 blur `vector<int>` buffers every call; calls `sample_bilinear()` 3× per bevel pixel (unpacking all RGB channels only to drop 2); calls extern `cbrt`/`sqrt` per corner pixel.
   - `render()` joins all damage rects into one bounding box `all` for `VOSFB_FLUSH` (`L1974-1979`), so opposite-corner updates flush the entire screen.
   - `compose()` occlusion splitting has no cap on sub-rectangles (`L2038-2065`).
   - `schedule()` and `render()` iterate `clients.keys() × c.windows.keys()` on every wakeup/frame.
   - `set_cursor()` re-parses ASCII art and allocates/scales two 16 KiB buffers on every shape change.

4. **`vshell.vl` blocking `fork+exec+waitpid`, disk font reload & `memfd` churn during Dock drag (`user/display/vshell.vl:38-43, 181-211, 505, 648-698, 840`)**
   - Live Dock resize spawns `vsettings` synchronously with `waitpid`, reopens `.ttf` fonts from disk every 1 pt change, and calls `dock.resize()` (`memfd_create`/`mmap`/`munmap`) every frame.

5. **Idle memory bloat (`user/display/vgreeter.vl:278, 370-405`, `vdisplay.vl:2743`)**
   - Hidden `vgreeter` holds **52.7 MiB RSS** (+20.7 MiB server copy = ~73 MiB) and wakes every 1 s / repaints 5.18M pixels every minute while logged in.
   - `vdisplay.old_wallpaper` (20.7 MiB at 2x) is never cleared after `wp_fade` reaches `1.0`.

### Medium / Low Priority

6. **`vd_text.c` 24-iteration `lin_to_srgb()` binary search per glyph pixel (`user/lib/vd_text.c:103-151, 218-246`)**
   - Replace with a direct quantized LUT. Also add cache eviction and share a single `'?'` bitmap sentinel for missing code points.

7. **Desktop apps full-window redraws & per-draw `Canvas` allocations (`paint.vl:217`, `vshell.vl:609`, `vfiles.vl:672`, `vedit.vl:312`, `vprefs.vl:618`, `vmon.vl:731`)**
   - All apps except `vclock.vl` allocate a fresh `paint.Canvas` every `draw()`; `Canvas.text()` allocates a temp mask per string; none except `vterm.vl` use `win.damage_rect()`.
   - `vterm.vl:148-193, 219-222, 523`: per-cell `selection_bounds()` during `BY_WORD` select; full redraw on scrollback output and drag selection motion.
   - `vmon.vl:346-396, 855-862`: polls all `/proc/<pid>/status` every 500 ms even off the Processes tab; O(N²) sort; `Canvas.line()` computes `sqrt()` per pixel.
   - `vfiles.vl:162-192, 312-322`: calls `stat` + `lstat` on every entry (should `lstat` first); recursive allocating merge sort with `.to_lower()` per compare.
   - `vedit.vl:148-151, 216-237, 508-534`: O(N²) string concat on save; full `vector<string>` rebuild on newline/join.
   - `image.vl:51-83, 105-128` & `vdisplay.vl:2769-2779`: column-major fallback wallpaper writes (cache-unfriendly).
   - `vprefs.vl:78-84, 258, 310-322`: blocking `waitpid` on toggles, uncached thumbnails, O(n²) password masking.
   - `vsession.c:1060`: 500 ms idle `poll()` timeout instead of self-pipe/`ppoll`.

---

## 5. Vitra 3D Engine (Virgl & CPU Rasterizer)

### High Priority

1. **Virgl unconditional fence wait on every `cmd_flush()` (`user/vitra/src/virgl.c:127-146`)**
   - Blocks in `VOSGPU_WAIT_FENCE` after every pass and every 64 KiB command buffer fill, eliminating CPU/GPU overlap.
2. **Virgl unconditional full-FB `readback_tex()` every pass (`user/vitra/src/virgl.c:496-515, 955-962`)**
   - Issues `VOSGPU_TRANSFER_FROM_HOST` + full `memcpy` even when the target stays on the GPU.

### Medium / Low Priority

3. **Virgl redundant state re-emission & full uploads (`user/vitra/src/virgl.c:55-68, 361-376, 437-458, 723-737, 790-921`)**
   - Cache last-bound pipeline/state, track dirty buffer `[offset, size)` sub-ranges, and cache `pl->gpu` (including unsupported marker) to avoid repeated `ir_lock` scans.
4. **CPU rasterizer & thread pool (`user/vitra/src/raster.c:21, 29-37, 101-106, 130-168`, `pool.c:30-42, 91-114`, `queue.c:210-217, 270`, `present.c:106-114`)**
   - Skip `1.0f / wv` on uncovered slow-path lanes; guard `soff` on `msaa`; step `z0`/`w0`/`v0` across rows; run tiny vertex batches inline instead of waking the thread pool; reuse `bins` across passes; pass damage rects from `present.c` and use `VOSFB_FLUSH_ASYNC` on framebuffer surface.
