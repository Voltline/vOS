#!/usr/bin/env python3
"""Check a vFS v4 (or legacy v3) disk image for consistency (read-only). Exits non-zero on problems."""

import argparse
import mmap
import os
import struct
import sys
import zlib

BLOCK = 4096
PTRS = BLOCK // 4

MAGIC_V3 = 0x33534656
MAGIC_V4 = 0x34534656
MAGIC_V5 = 0x35534656
RO_COMPAT_META_CSUM = 1 << 0
INCOMPAT_JOURNAL = 1 << 0
INCOMPAT_EXTENTS = 1 << 1
INCOMPAT_REFLINK = 1 << 2
INCOMPAT_SUPPORTED = INCOMPAT_JOURNAL | INCOMPAT_EXTENTS | INCOMPAT_REFLINK
INO_FLAG_EXTENTS = 1 << 0
EXT_MAGIC = 0xF30A5655
EXT_INLINE_MAX = 3
EXT_BLOCK_MAX = 255
REFCNTS_PER_BLOCK = BLOCK // 2
J_MAGIC = 0x4C4E524A
J_VERSION = 1
J_HDR_MAGIC = 0x44484A56
J_CMT_MAGIC = 0x4D434A56
J_MAX_BLOCKS = 256


def replay_v4_journal(img: bytearray, j_start: int, j_blocks: int) -> tuple[list[str], int, int]:
    errors = []
    js_off = j_start * BLOCK
    j_magic, j_ver, ring_blocks, head, start_seq, j_crc = struct.unpack_from("<4IQI", img, js_off)
    calc_crc = zlib.crc32(img[js_off : js_off + 24]) & 0xFFFFFFFF
    if j_magic != J_MAGIC or j_ver != J_VERSION:
        return [f"bad journal superblock magic={j_magic:#x} version={j_ver}"], 0, 0
    if ring_blocks != j_blocks - 1 or head >= ring_blocks:
        return [f"bad journal geometry ring={ring_blocks} head={head}"], 0, 0
    if j_crc != calc_crc:
        return [f"bad journal superblock crc={j_crc:#x} expected={calc_crc:#x}"], 0, 0

    ring_base = j_start + 1
    slot = head
    seq = start_seq
    replayed_tx = 0
    replayed_blocks = 0

    while replayed_tx < ring_blocks:
        d_blk = ring_base + (slot % ring_blocks)
        d_off = d_blk * BLOCK
        d_magic, count, d_seq, d_crc, _ = struct.unpack_from("<IIQII", img, d_off)
        if d_magic != J_HDR_MAGIC or d_seq != seq or count == 0 or count > J_MAX_BLOCKS:
            break
        if count + 2 > ring_blocks:
            break

        c_blk = ring_base + ((slot + 1 + count) % ring_blocks)
        c_off = c_blk * BLOCK
        c_magic, c_count, c_seq, c_data_crc, c_crc = struct.unpack_from("<IIQII", img, c_off)
        c_calc = zlib.crc32(img[c_off : c_off + 20]) & 0xFFFFFFFF
        if (c_magic != J_CMT_MAGIC or c_count != count or c_seq != seq or
                c_data_crc != d_crc or c_crc != c_calc):
            break

        # Verify CRC32 over descriptor (with crc32=0) + all payload blocks.
        d_copy = bytearray(img[d_off : d_off + BLOCK])
        struct.pack_into("<I", d_copy, 16, 0)
        crc = zlib.crc32(d_copy)
        for i in range(count):
            p_blk = ring_base + ((slot + 1 + i) % ring_blocks)
            p_off = p_blk * BLOCK
            crc = zlib.crc32(img[p_off : p_off + BLOCK], crc)
        crc &= 0xFFFFFFFF
        if crc != d_crc:
            break

        targets = struct.unpack_from(f"<{count}I", img, d_off + 24)
        total_blocks = len(img) // BLOCK
        if any(t >= total_blocks for t in targets):
            errors.append(f"journal tx {seq}: target block out of range")
            break
        for i, tgt in enumerate(targets):
            p_blk = ring_base + ((slot + 1 + i) % ring_blocks)
            p_off = p_blk * BLOCK
            t_off = tgt * BLOCK
            img[t_off : t_off + BLOCK] = img[p_off : p_off + BLOCK]

        slot = (slot + count + 2) % ring_blocks
        seq += 1
        replayed_tx += 1
        replayed_blocks += count

    return errors, replayed_tx, replayed_blocks


def check(path: str, replay_journal: bool = False) -> list[str]:
    errors = []
    if os.path.getsize(path) < BLOCK:
        return ["image smaller than one block"]
    # A private mapping rather than a copy in memory: a journal replay changes only this view, and
    # the image's size does not become the checker's memory
    with open(path, "rb") as f:
        img = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_COPY)
    magic, version, bs, total, inode_count, bm_start, bm_blocks, ino_start, ino_blocks, data_start = struct.unpack_from("<10I", img)
    csum_start = 0
    csum_blocks = 0
    refcnt_start = 0
    refcnt_blocks = 0
    has_csum = False
    has_reflink = False
    if (magic, version, bs) == (MAGIC_V5, 5, BLOCK):
        j_start, j_blocks, compat, ro_compat, incompat, csum_start, csum_blocks, sb_crc, refcnt_start, refcnt_blocks = struct.unpack_from("<10I", img, 40)
        sb_blk = bytearray(img[:BLOCK])
        struct.pack_into("<I", sb_blk, 68, 0)
        sb_calc = zlib.crc32(sb_blk) & 0xFFFFFFFF
        if sb_crc != sb_calc:
            return [f"bad v5 superblock crc={sb_crc:#x} expected={sb_calc:#x}"]
        if incompat & ~INCOMPAT_SUPPORTED:
            return [f"unsupported v5 incompat features={incompat & ~INCOMPAT_SUPPORTED:#x}"]
        if incompat & INCOMPAT_JOURNAL:
            if j_start != 1 or j_blocks < 8 or j_start + j_blocks > bm_start:
                return [f"bad v5 journal layout start={j_start} blocks={j_blocks} bm_start={bm_start}"]
            js_off = j_start * BLOCK
            if js_off + BLOCK > len(img):
                return [f"journal superblock out of image bounds: {j_start}"]
            j_magic, j_ver, ring_blocks, head, _, j_crc = struct.unpack_from("<4IQI", img, js_off)
            calc_crc = zlib.crc32(img[js_off : js_off + 24]) & 0xFFFFFFFF
            if j_magic != J_MAGIC or j_ver != J_VERSION or ring_blocks != j_blocks - 1 or head >= ring_blocks or j_crc != calc_crc:
                return [f"bad journal superblock magic={j_magic:#x} ver={j_ver} ring={ring_blocks} head={head}"]
            if replay_journal:
                j_errs, _, _ = replay_v4_journal(img, j_start, j_blocks)
                if j_errs:
                    return j_errs
        if ro_compat & RO_COMPAT_META_CSUM:
            if csum_start < ino_start + ino_blocks or csum_start + csum_blocks > data_start or csum_blocks * PTRS < total:
                return [f"bad v5 csum table layout start={csum_start} blocks={csum_blocks} data={data_start} total={total}"]
            has_csum = True
        if incompat & INCOMPAT_REFLINK:
            min_start = csum_start + csum_blocks if has_csum else ino_start + ino_blocks
            if refcnt_start < min_start or refcnt_start + refcnt_blocks > data_start or refcnt_blocks * REFCNTS_PER_BLOCK < total:
                return [f"bad v5 refcnt table layout start={refcnt_start} blocks={refcnt_blocks} data={data_start} total={total}"]
            has_reflink = True
    elif (magic, version, bs) == (MAGIC_V4, 4, BLOCK):
        j_start, j_blocks = struct.unpack_from("<2I", img, 40)
        if j_start != 1 or j_blocks < 8 or j_start + j_blocks > bm_start:
            return [f"bad v4 journal layout start={j_start} blocks={j_blocks} bm_start={bm_start}"]
        js_off = j_start * BLOCK
        if js_off + BLOCK > len(img):
            return [f"journal superblock out of image bounds: {j_start}"]
        j_magic, j_ver, ring_blocks, head, _, j_crc = struct.unpack_from("<4IQI", img, js_off)
        calc_crc = zlib.crc32(img[js_off : js_off + 24]) & 0xFFFFFFFF
        if j_magic != J_MAGIC or j_ver != J_VERSION or ring_blocks != j_blocks - 1 or head >= ring_blocks or j_crc != calc_crc:
            return [f"bad journal superblock magic={j_magic:#x} ver={j_ver} ring={ring_blocks} head={head}"]
        if replay_journal:
            j_errs, _, _ = replay_v4_journal(img, j_start, j_blocks)
            if j_errs:
                return j_errs
    elif (magic, version, bs) != (MAGIC_V3, 3, BLOCK):
        return ["bad superblock"]

    if not (0 < total <= len(img) // BLOCK):
        return [f"bad total block count {total} for image size {len(img)}"]
    if not (1 <= bm_start < ino_start < data_start <= total):
        return [f"bad layout bm={bm_start} ino={ino_start} data={data_start} total={total}"]
    if bm_start * BLOCK + (total + 7) // 8 > ino_start * BLOCK:
        return [f"bitmap overflows into inode table bm={bm_start} ino={ino_start} total={total}"]
    if ino_start * BLOCK + inode_count * 128 > data_start * BLOCK:
        return [f"inode table overflows into data area ino={ino_start} count={inode_count} data={data_start}"]

    def verify_meta_crc(label: str, blk: int) -> None:
        if not has_csum:
            return
        expected = struct.unpack_from("<I", img, csum_start * BLOCK + blk * 4)[0]
        actual = zlib.crc32(img[blk * BLOCK : (blk + 1) * BLOCK]) & 0xFFFFFFFF
        if actual != expected:
            errors.append(f"{label} block {blk}: crc={actual:#x} expected={expected:#x}")

    if has_csum:
        for b in range(bm_start, bm_start + bm_blocks):
            verify_meta_crc("bitmap", b)
        for b in range(ino_start, ino_start + ino_blocks):
            verify_meta_crc("inode", b)
        if has_reflink:
            for b in range(refcnt_start, refcnt_start + refcnt_blocks):
                verify_meta_crc("refcnt", b)

    inodes = {}
    for ino in range(1, inode_count):
        off = ino_start * BLOCK + ino * 128
        mode, nlink, _, _, blocks, size = struct.unpack_from("<HHIIIQ", img, off)
        if mode:
            ino_flags = struct.unpack_from("<I", img, off + 108)[0]
            if ino_flags & INO_FLAG_EXTENTS:
                raw_ext = bytes(img[off + 48 : off + 104])
                inodes[ino] = (mode, nlink, blocks, size, ino_flags, raw_ext)
            else:
                ptrs = struct.unpack_from("<14I", img, off + 48)
                inodes[ino] = (mode, nlink, blocks, size, ino_flags, ptrs)

    owner = {}
    refcounts = {}

    def claim(ino: int, blk: int, shared_ok: bool = False) -> bool:
        if not data_start <= blk < total:
            errors.append(f"inode {ino}: block {blk} out of range")
            return False
        if blk in owner and not (shared_ok and owner[blk] == "data"):
            errors.append(f"block {blk} used by inodes {owner[blk]} and {ino}")
            return False
        owner[blk] = "data" if shared_ok else ino
        refcounts[blk] = refcounts.get(blk, 0) + 1
        return True

    def table(blk: int) -> tuple:
        return struct.unpack_from(f"<{PTRS}I", img, blk * BLOCK)

    def walk_ext_entries(ino: int, raw: bytes, max_entries: int, clean_map: dict) -> int:
        magic_e, entries, depth = struct.unpack_from("<IHH", raw, 0)
        if magic_e != EXT_MAGIC or entries > max_entries or depth > 2:
            errors.append(f"inode {ino}: invalid extent header magic={magic_e:#x} entries={entries} depth={depth}")
            return 0
        claimed = 0
        prev_end = -1
        for i in range(entries):
            if depth == 0:
                lbn, ln, pbn = struct.unpack_from("<IIQ", raw, 8 + i * 16)
                if ln == 0 or lbn < prev_end:
                    errors.append(f"inode {ino}: unsorted/empty extent lbn={lbn} len={ln} prev_end={prev_end}")
                    continue
                prev_end = lbn + ln
                for k in range(ln):
                    p = pbn + k
                    if claim(ino, p, shared_ok=has_reflink):
                        claimed += 1
                        clean_map[lbn + k] = p
            else:
                lbn, _, child_blk = struct.unpack_from("<IIQ", raw, 8 + i * 16)
                if lbn < prev_end:
                    errors.append(f"inode {ino}: unsorted extent index lbn={lbn}")
                prev_end = lbn
                if claim(ino, child_blk, shared_ok=False):
                    claimed += 1
                    verify_meta_crc(f"inode {ino} ext", child_blk)
                    child_raw = bytes(img[child_blk * BLOCK : (child_blk + 1) * BLOCK])
                    claimed += walk_ext_entries(ino, child_raw, EXT_BLOCK_MAX, clean_map)
        return claimed

    maps = {}
    for ino, (mode, nlink, blocks, size, ino_flags, ptrs) in inodes.items():
        if ino_flags & INO_FLAG_EXTENTS:
            clean_map = {}
            claimed = walk_ext_entries(ino, ptrs, EXT_INLINE_MAX, clean_map)
            maps[ino] = clean_map
            if claimed != blocks:
                errors.append(f"inode {ino}: records {blocks} blocks, uses {claimed}")
            if clean_map and max(clean_map) >= -(-size // BLOCK):
                errors.append(f"inode {ino}: blocks beyond its size {size}")
            continue
        claimed = 0
        mapping = dict(enumerate(ptrs[:12]))
        if ptrs[12] and claim(ino, ptrs[12]):
            claimed += 1
            verify_meta_crc(f"inode {ino} indirect", ptrs[12])
            mapping.update((12 + i, p) for i, p in enumerate(table(ptrs[12])))
        if ptrs[13] and claim(ino, ptrs[13]):
            claimed += 1
            verify_meta_crc(f"inode {ino} double_indirect", ptrs[13])
            for o, inner in enumerate(table(ptrs[13])):
                if inner and claim(ino, inner):
                    claimed += 1
                    verify_meta_crc(f"inode {ino} indirect2", inner)
                    mapping.update((12 + PTRS + o * PTRS + i, p) for i, p in enumerate(table(inner)))
        clean_map = {}
        for lbn, p in mapping.items():
            if p and claim(ino, p):
                claimed += 1
                clean_map[lbn] = p
        maps[ino] = clean_map
        if claimed != blocks:
            errors.append(f"inode {ino}: records {blocks} blocks, uses {claimed}")
        if clean_map and max(clean_map) >= -(-size // BLOCK):
            errors.append(f"inode {ino}: blocks beyond its size {size}")

    links = dict.fromkeys(inodes, 0)
    links[1] = 2
    parent_of = {}
    children_of = {}
    for ino, (mode, nlink, _, size, _, _) in inodes.items():
        if mode & 0o170000 != 0o040000:
            continue
        if nlink == 0:
            errors.append(f"directory {ino} is unlinked but not freed")
        names = set()
        for lbn in range(size // BLOCK):
            blk = maps[ino].get(lbn)
            if blk is None:
                errors.append(f"directory {ino}: missing block {lbn}")
                continue
            verify_meta_crc(f"directory {ino}", blk)
            base, off = blk * BLOCK, 0
            while off < BLOCK:
                child, rec, nlen = struct.unpack_from("<IHB", img, base + off)
                if rec < 8 or rec % 4 or off + rec > BLOCK or 8 + nlen > rec:
                    errors.append(f"directory {ino}: corrupt record at block {lbn} offset {off}")
                    break
                if child:
                    name = bytes(img[base + off + 8 : base + off + 8 + nlen])
                    if name in names:
                        errors.append(f"directory {ino}: duplicate name {name!r}")
                    names.add(name)
                    if name == b".":
                        if child != ino:
                            errors.append(f"directory {ino}: '.' points to {child}")
                    elif name == b"..":
                        if child not in inodes or inodes[child][0] & 0o170000 != 0o040000:
                            errors.append(f"directory {ino}: '..' points to invalid inode {child}")
                    elif child not in inodes:
                        errors.append(f"directory {ino}: {name!r} points to free inode {child}")
                    elif inodes[child][0] & 0o170000 == 0o040000:
                        if child in parent_of and parent_of[child] != ino:
                            errors.append(f"directory {child}: multiple parents {parent_of[child]} and {ino}")
                        else:
                            parent_of[child] = ino
                        children_of.setdefault(ino, []).append(child)
                        links[child] += 2
                        links[ino] += 1
                    else:
                        links[child] += 1
                off += rec
    if 1 in inodes:
        visited = set()
        stack = [1]
        while stack:
            d = stack.pop()
            if d in visited:
                errors.append(f"directory cycle detected at inode {d}")
                continue
            visited.add(d)
            for c in children_of.get(d, ()):
                stack.append(c)
    for ino, count in links.items():
        if inodes[ino][1] != count:
            errors.append(f"inode {ino}: link count {inodes[ino][1]}, found {count}")

    for blk in range(data_start, total):
        used = bool(img[bm_start * BLOCK + blk // 8] >> (blk % 8) & 1)
        expected_rc = refcounts.get(blk, 0)
        if used != (expected_rc > 0):
            errors.append(f"block {blk}: " + ("leaked" if used else "in use but marked free"))
        if has_reflink:
            got_rc = struct.unpack_from("<H", img, refcnt_start * BLOCK + blk * 2)[0]
            if got_rc != expected_rc:
                errors.append(f"block {blk}: refcnt={got_rc} expected={expected_rc}")
    return errors


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Check a vFS v4/v3 disk image.")
    parser.add_argument("--replay", action="store_true", help="replay valid v4 journal transactions in memory before checking")
    parser.add_argument("image", help="disk image path")
    args = parser.parse_args()
    problems = check(args.image, replay_journal=args.replay)
    for p in problems[:50]:
        print(p)
    print(f"{args.image}: " + (f"{len(problems)} problem(s)" if problems else "clean"))
    sys.exit(1 if problems else 0)
