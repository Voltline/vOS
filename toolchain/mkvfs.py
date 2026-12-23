#!/usr/bin/env python3
"""Pack host files into a vFS v1 disk image (4 KiB blocks) for vOS VirtIO-blk."""

import argparse
import os
import struct
import sys

MAGIC = 0x31534656  # "VFS1"
VERSION = 1
BLOCK_SIZE = 4096
INODE_COUNT = 256
INODE_SIZE = 64
DIRENT_SIZE = 64
DIRECT_BLOCKS = 12
BITMAP_BLOCK = 1
INODE_START_BLOCK = 2
INODE_BLOCKS = (INODE_COUNT * INODE_SIZE) // BLOCK_SIZE  # 4
DATA_START_BLOCK = INODE_START_BLOCK + INODE_BLOCKS      # 6

TYPE_FREE = 0
TYPE_FILE = 1
TYPE_DIR = 2


class VfsImageBuilder:
    def __init__(self, total_blocks: int):
        self.total_blocks = total_blocks
        self.data = bytearray(total_blocks * BLOCK_SIZE)
        self.bitmap = bytearray(BLOCK_SIZE)
        self.inodes = [None] * INODE_COUNT

        # Reserve metadata blocks 0..DATA_START_BLOCK-1
        for b in range(DATA_START_BLOCK):
            self._mark_block(b)

        # Create root directory at inode 1
        self.inodes[1] = {
            "type": TYPE_DIR,
            "mode": 0o755,
            "size": 0,
            "direct": [0] * DIRECT_BLOCKS,
            "indirect": 0,
            "entries": [],
        }

    def _mark_block(self, blk: int) -> None:
        self.bitmap[blk // 8] |= 1 << (blk % 8)

    def _alloc_block(self) -> int:
        for b in range(DATA_START_BLOCK, self.total_blocks):
            if not (self.bitmap[b // 8] & (1 << (b % 8))):
                self._mark_block(b)
                return b
        raise RuntimeError("vFS image out of free blocks")

    def _alloc_inode(self, itype: int, mode: int) -> int:
        for ino in range(2, INODE_COUNT):
            if self.inodes[ino] is None:
                self.inodes[ino] = {
                    "type": itype,
                    "mode": mode,
                    "size": 0,
                    "direct": [0] * DIRECT_BLOCKS,
                    "indirect": 0,
                    "entries": [] if itype == TYPE_DIR else None,
                }
                return ino
        raise RuntimeError("vFS image out of free inodes")

    def _write_block(self, blk: int, payload: bytes) -> None:
        assert len(payload) <= BLOCK_SIZE
        off = blk * BLOCK_SIZE
        self.data[off : off + len(payload)] = payload

    def _write_inode_data(self, ino: int, payload: bytes) -> None:
        node = self.inodes[ino]
        node["size"] = len(payload)
        num_blocks = (len(payload) + BLOCK_SIZE - 1) // BLOCK_SIZE
        indirect_ptrs = []

        for i in range(num_blocks):
            chunk = payload[i * BLOCK_SIZE : (i + 1) * BLOCK_SIZE]
            blk = self._alloc_block()
            self._write_block(blk, chunk)
            if i < DIRECT_BLOCKS:
                node["direct"][i] = blk
            else:
                indirect_ptrs.append(blk)

        if indirect_ptrs:
            if len(indirect_ptrs) > BLOCK_SIZE // 4:
                raise RuntimeError("file exceeds vFS single-indirect limit")
            ind_blk = self._alloc_block()
            node["indirect"] = ind_blk
            ind_bytes = struct.pack(f"<{len(indirect_ptrs)}I", *indirect_ptrs)
            self._write_block(ind_blk, ind_bytes)

    def ensure_dir(self, path: str) -> int:
        parts = [p for p in path.strip("/").split("/") if p]
        cur = 1
        for part in parts:
            found = None
            for child_ino, child_name in self.inodes[cur]["entries"]:
                if child_name == part:
                    found = child_ino
                    break
            if found is None:
                found = self._alloc_inode(TYPE_DIR, 0o755)
                self.inodes[cur]["entries"].append((found, part))
            cur = found
        return cur

    def add_file(self, dst_path: str, host_path: str, mode: int = 0o755) -> None:
        dst_path = dst_path.strip("/")
        parent_path, name = os.path.split(dst_path)
        parent_ino = self.ensure_dir(parent_path)
        ino = self._alloc_inode(TYPE_FILE, mode)
        with open(host_path, "rb") as f:
            payload = f.read()
        self._write_inode_data(ino, payload)
        self.inodes[parent_ino]["entries"].append((ino, name))

    def finalize(self, out_path: str) -> None:
        # Serialize all directory entries into their data blocks
        for ino in range(1, INODE_COUNT):
            node = self.inodes[ino]
            if node and node["type"] == TYPE_DIR:
                raw = bytearray()
                for child_ino, child_name in node["entries"]:
                    name_bytes = child_name.encode("utf-8")[:59]
                    raw += struct.pack("<I60s", child_ino, name_bytes)
                self._write_inode_data(ino, bytes(raw))

        # Write superblock (Block 0)
        sb = struct.pack(
            "<IIIIIIII",
            MAGIC,
            VERSION,
            BLOCK_SIZE,
            self.total_blocks,
            INODE_COUNT,
            BITMAP_BLOCK,
            INODE_START_BLOCK,
            DATA_START_BLOCK,
        )
        self._write_block(0, sb)

        # Write allocation bitmap (Block 1)
        self._write_block(BITMAP_BLOCK, bytes(self.bitmap))

        # Write inode table (Blocks 2..5)
        for ino in range(1, INODE_COUNT):
            node = self.inodes[ino]
            if not node:
                continue
            packed = struct.pack(
                "<HHI12III",
                node["type"],
                node["mode"],
                node["size"],
                *node["direct"],
                node["indirect"],
                0,
            )
            off = INODE_START_BLOCK * BLOCK_SIZE + ino * INODE_SIZE
            self.data[off : off + INODE_SIZE] = packed

        os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
        with open(out_path, "wb") as f:
            f.write(self.data)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build a vFS v1 disk image for vOS.")
    parser.add_argument("-o", "--output", required=True, help="Output disk image path")
    parser.add_argument("--size-mb", type=int, default=4, help="Disk size in MiB (default: 4)")
    parser.add_argument(
        "--file",
        action="append",
        default=[],
        metavar="DST=SRC",
        help="Add host file SRC at image path DST (e.g. /bin/sh=build/user_sh.elf)",
    )
    args = parser.parse_args()

    total_blocks = (args.size_mb * 1024 * 1024) // BLOCK_SIZE
    builder = VfsImageBuilder(total_blocks)
    builder.ensure_dir("/bin")
    builder.ensure_dir("/home")

    for spec in args.file:
        if "=" not in spec:
            print(f"Invalid --file spec {spec!r}; expected DST=SRC", file=sys.stderr)
            return 1
        dst, src = spec.split("=", 1)
        builder.add_file(dst, src)

    builder.finalize(args.output)
    print(f"Built vFS v1 image: {args.output} ({args.size_mb} MiB, {len(args.file)} files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
