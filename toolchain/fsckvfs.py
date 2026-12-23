#!/usr/bin/env python3
"""Check a vFS v3 disk image for consistency (read-only). Exits non-zero on problems."""

import struct
import sys

BLOCK = 4096
PTRS = BLOCK // 4


def check(path: str) -> list[str]:
    errors = []
    with open(path, "rb") as f:
        img = f.read()
    magic, version, bs, total, inode_count, bm_start, _, ino_start, _, data_start = struct.unpack_from("<10I", img)
    if (magic, version, bs) != (0x33534656, 3, BLOCK):
        return ["bad superblock"]

    inodes = {}
    for ino in range(1, inode_count):
        off = ino_start * BLOCK + ino * 128
        mode, nlink, _, _, blocks, size = struct.unpack_from("<HHIIIQ", img, off)
        if mode:
            ptrs = struct.unpack_from("<14I", img, off + 48)
            inodes[ino] = (mode, nlink, blocks, size, ptrs)

    owner = {}

    def claim(ino: int, blk: int) -> bool:
        if not data_start <= blk < total:
            errors.append(f"inode {ino}: block {blk} out of range")
            return False
        if blk in owner:
            errors.append(f"block {blk} used by inodes {owner[blk]} and {ino}")
        owner[blk] = ino
        return True

    def table(blk: int) -> tuple:
        return struct.unpack_from(f"<{PTRS}I", img, blk * BLOCK)

    maps = {}
    for ino, (mode, nlink, blocks, size, ptrs) in inodes.items():
        before = len(owner)
        mapping = dict(enumerate(ptrs[:12]))
        if ptrs[12] and claim(ino, ptrs[12]):
            mapping.update((12 + i, p) for i, p in enumerate(table(ptrs[12])))
        if ptrs[13] and claim(ino, ptrs[13]):
            for o, inner in enumerate(table(ptrs[13])):
                if inner and claim(ino, inner):
                    mapping.update((12 + PTRS + o * PTRS + i, p) for i, p in enumerate(table(inner)))
        mapping = {lbn: p for lbn, p in mapping.items() if p and claim(ino, p)}
        maps[ino] = mapping
        if len(owner) - before != blocks:
            errors.append(f"inode {ino}: records {blocks} blocks, uses {len(owner) - before}")
        if mapping and max(mapping) >= -(-size // BLOCK):
            errors.append(f"inode {ino}: blocks beyond its size {size}")

    links = dict.fromkeys(inodes, 0)
    links[1] = 2
    for ino, (mode, nlink, _, size, _) in inodes.items():
        if mode & 0o170000 != 0o040000:
            continue
        if nlink == 0:
            errors.append(f"directory {ino} is unlinked but not freed")
        names = set()
        for lbn in range(size // BLOCK):
            base, off = maps[ino].get(lbn, 0) * BLOCK, 0
            while off < BLOCK:
                child, rec, nlen = struct.unpack_from("<IHB", img, base + off)
                if rec < 8 or rec % 4 or off + rec > BLOCK or 8 + nlen > rec:
                    errors.append(f"directory {ino}: corrupt record at block {lbn} offset {off}")
                    break
                if child:
                    name = img[base + off + 8 : base + off + 8 + nlen]
                    if name in names:
                        errors.append(f"directory {ino}: duplicate name {name!r}")
                    names.add(name)
                    if child not in inodes:
                        errors.append(f"directory {ino}: {name!r} points to free inode {child}")
                    elif inodes[child][0] & 0o170000 == 0o040000:
                        links[child] += 2
                        links[ino] += 1
                    else:
                        links[child] += 1
                off += rec
    for ino, count in links.items():
        if inodes[ino][1] != count:
            errors.append(f"inode {ino}: link count {inodes[ino][1]}, found {count}")

    for blk in range(data_start, total):
        used = bool(img[bm_start * BLOCK + blk // 8] >> (blk % 8) & 1)
        if used != (blk in owner):
            errors.append(f"block {blk}: " + ("leaked" if used else "in use but marked free"))
    return errors


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} IMAGE")
    problems = check(sys.argv[1])
    for p in problems[:50]:
        print(p)
    print(f"{sys.argv[1]}: " + (f"{len(problems)} problem(s)" if problems else "clean"))
    sys.exit(1 if problems else 0)
