#!/usr/bin/env python3
"""Pack host files into a vFS v4 disk image (4 KiB blocks, ordered metadata journal)."""

import argparse
import os
import struct
import sys
import time
import zlib

MAGIC = 0x34534656  # "VFS4"
VERSION = 4
J_MAGIC = 0x4C4E524A  # "JRNL"
J_VERSION = 1
BLOCK_SIZE = 4096
INODE_SIZE = 128
DIRECT_BLOCKS = 12
PTRS_PER_BLOCK = BLOCK_SIZE // 4
ROOT_INO = 1

S_IFDIR = 0o040000
S_IFREG = 0o100000
S_IFLNK = 0o120000


class Inode:
    def __init__(self, mode: int):
        self.mode = mode
        self.nlink = 2 if mode & 0o170000 == S_IFDIR else 1
        self.uid = self.gid = 0
        self.size = 0
        self.blocks = 0
        self.direct = [0] * DIRECT_BLOCKS
        self.indirect = 0
        self.double_indirect = 0
        self.entries: dict[str, int] = {}


class VfsImageBuilder:
    def __init__(self, total_blocks: int, inode_count: int):
        self.total_blocks = total_blocks
        self.inode_count = inode_count
        self.data = bytearray(total_blocks * BLOCK_SIZE)
        self.journal_start = 1
        self.journal_blocks = min(256, max(16, total_blocks // 32))
        self.bitmap_start = self.journal_start + self.journal_blocks
        self.bitmap_blocks = -(-total_blocks // (BLOCK_SIZE * 8))
        self.inode_start = self.bitmap_start + self.bitmap_blocks
        self.inode_blocks = -(-inode_count * INODE_SIZE // BLOCK_SIZE)
        self.data_start = self.inode_start + self.inode_blocks
        self.next_block = self.data_start
        self.inodes = [None, Inode(S_IFDIR | 0o755)]

    def _alloc_block(self, node: Inode, payload: bytes) -> int:
        blk = self.next_block
        if blk >= self.total_blocks:
            raise SystemExit("mkvfs: image is full; increase --size-mb")
        self.next_block += 1
        node.blocks += 1
        self.data[blk * BLOCK_SIZE : blk * BLOCK_SIZE + len(payload)] = payload
        return blk

    def _alloc_table(self, node: Inode, ptrs: list[int]) -> int:
        return self._alloc_block(node, struct.pack(f"<{len(ptrs)}I", *ptrs))

    def _write_data(self, node: Inode, payload: bytes) -> None:
        node.size = len(payload)
        ptrs = [
            self._alloc_block(node, payload[off : off + BLOCK_SIZE])
            for off in range(0, len(payload), BLOCK_SIZE)
        ]
        node.direct[: len(ptrs[:DIRECT_BLOCKS])] = ptrs[:DIRECT_BLOCKS]
        ptrs = ptrs[DIRECT_BLOCKS:]
        if ptrs:
            node.indirect = self._alloc_table(node, ptrs[:PTRS_PER_BLOCK])
        ptrs = ptrs[PTRS_PER_BLOCK:]
        if ptrs:
            outer = [
                self._alloc_table(node, ptrs[i : i + PTRS_PER_BLOCK])
                for i in range(0, len(ptrs), PTRS_PER_BLOCK)
            ]
            if len(outer) > PTRS_PER_BLOCK:
                raise SystemExit("mkvfs: file exceeds the double-indirect limit")
            node.double_indirect = self._alloc_table(node, outer)

    def _add(self, path: str, mode: int) -> Inode:
        parent, name = os.path.split(path.strip("/"))
        dir_node = self.inodes[self.ensure_dir(parent)]
        if len(self.inodes) >= self.inode_count:
            raise SystemExit("mkvfs: out of inodes")
        if name in dir_node.entries:
            raise SystemExit(f"mkvfs: duplicate path {path}")
        dir_node.entries[name] = len(self.inodes)
        node = Inode(mode)
        self.inodes.append(node)
        if mode & 0o170000 == S_IFDIR:
            dir_node.nlink += 1
        return node

    def ensure_dir(self, path: str, perm: int = 0o755) -> int:
        cur, walked = ROOT_INO, ""
        for part in filter(None, path.split("/")):
            walked += "/" + part
            if part not in self.inodes[cur].entries:
                self._add(walked, S_IFDIR | perm)
            cur = self.inodes[cur].entries[part]
        return cur

    def add_file(self, path: str, payload: bytes, perm: int) -> None:
        self._write_data(self._add(path, S_IFREG | perm), payload)

    def add_symlink(self, path: str, target: str) -> None:
        self._write_data(self._add(path, S_IFLNK | 0o777), target.encode())

    @staticmethod
    def _pack_dir(entries: dict[str, int]) -> bytes:
        """Pack records into blocks; the last record of each block extends to its end."""
        blocks, records, used = [], [], 0

        def flush() -> None:
            nonlocal records, used
            out = b""
            for i, (ino, name, length) in enumerate(records):
                if i == len(records) - 1:
                    length += BLOCK_SIZE - used
                out += (struct.pack("<IHBB", ino, length, len(name), 0) + name).ljust(length, b"\0")
            blocks.append(out)
            records, used = [], 0

        for name, ino in entries.items():
            raw = name.encode()
            if len(raw) > 255:
                raise SystemExit(f"mkvfs: filename exceeds 255 bytes: {name!r}")
            length = (8 + len(raw) + 3) & ~3
            if used + length > BLOCK_SIZE:
                flush()
            records.append((ino, raw, length))
            used += length
        if records:
            flush()
        return b"".join(blocks)

    def finalize(self, out_path: str) -> None:
        for node in self.inodes[1:]:
            if node.mode & 0o170000 == S_IFDIR:
                self._write_data(node, self._pack_dir(node.entries))

        superblock = struct.pack(
            "<12I", MAGIC, VERSION, BLOCK_SIZE, self.total_blocks, self.inode_count,
            self.bitmap_start, self.bitmap_blocks, self.inode_start, self.inode_blocks,
            self.data_start, self.journal_start, self.journal_blocks,
        )
        self.data[: len(superblock)] = superblock

        j_hdr = struct.pack("<4IQ", J_MAGIC, J_VERSION, self.journal_blocks - 1, 0, 1)
        j_crc = zlib.crc32(j_hdr) & 0xFFFFFFFF
        j_sb = j_hdr + struct.pack("<I", j_crc)
        j_off = self.journal_start * BLOCK_SIZE
        self.data[j_off : j_off + len(j_sb)] = j_sb

        used = bytearray(self.bitmap_blocks * BLOCK_SIZE)
        for b in range(self.next_block):
            used[b // 8] |= 1 << (b % 8)
        off = self.bitmap_start * BLOCK_SIZE
        self.data[off : off + len(used)] = used

        now = time.time_ns()
        for ino, node in enumerate(self.inodes):
            if node is None:
                continue
            packed = struct.pack(
                "<HHIIIQQQQ12III24x", node.mode, node.nlink, node.uid, node.gid, node.blocks, node.size,
                now, now, now, *node.direct, node.indirect, node.double_indirect,
            )
            off = self.inode_start * BLOCK_SIZE + ino * INODE_SIZE
            self.data[off : off + INODE_SIZE] = packed

        os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
        with open(out_path, "wb") as f:
            f.write(self.data)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build a vFS v4 disk image for vOS.")
    parser.add_argument("-o", "--output", required=True, help="output disk image path")
    parser.add_argument("--size-mb", type=int, default=16, help="disk size in MiB")
    parser.add_argument("--inodes", type=int, default=8192, help="maximum number of files")
    parser.add_argument("--file", action="append", default=[], metavar="DST=SRC",
                        help="add host file SRC as DST; files in a bin or sbin directory are executable")
    parser.add_argument("--tree", action="append", default=[], metavar="DST=DIR",
                        help="add the files below host directory DIR to DST")
    parser.add_argument("--links", action="append", default=[], metavar="PATH=LIST",
                        help="link every name in the host file LIST, next to PATH, to PATH; "
                             "names that exist already are left alone")
    parser.add_argument("--symlink", action="append", default=[], metavar="DST=TARGET",
                        help="add a symbolic link")
    parser.add_argument("--mode", action="append", default=[], metavar="PATH=OCTAL",
                        help="set the permission bits of a file added earlier (e.g. 4755 for set-user-ID)")
    args = parser.parse_args()

    builder = VfsImageBuilder(args.size_mb * 1024 * 1024 // BLOCK_SIZE, args.inodes)
    for path in ("/bin", "/dev", "/etc", "/home", "/proc", "/run", "/sbin", "/tmp", "/usr"):
        builder.ensure_dir(path)
    builder.ensure_dir("/root", 0o700)
    # A home directory for the regular user in /etc/passwd
    home = builder.inodes[builder.ensure_dir("/home/vos")]
    home.uid = home.gid = 1000

    for spec in args.file:
        dst, _, src = spec.partition("=")
        with open(src, "rb") as f:
            executable = os.path.basename(os.path.dirname(dst)) in ("bin", "sbin")
            builder.add_file(dst, f.read(), 0o755 if executable else 0o644)
    for spec in args.tree:
        dst, _, src = spec.partition("=")
        for root, dirs, names in os.walk(src):
            kept_dirs = []
            for d in sorted(dirs):
                host_d = os.path.join(root, d)
                if os.path.islink(host_d):
                    builder.add_symlink(os.path.join(dst, os.path.relpath(host_d, src)), os.readlink(host_d))
                else:
                    kept_dirs.append(d)
            dirs[:] = kept_dirs
            for name in sorted(names):
                if name == ".DS_Store":
                    continue
                host = os.path.join(root, name)
                target_path = os.path.join(dst, os.path.relpath(host, src))
                if os.path.islink(host):
                    builder.add_symlink(target_path, os.readlink(host))
                else:
                    with open(host, "rb") as f:
                        mode = 0o755 if os.access(host, os.X_OK) else 0o644 # Programs stay executable
                        builder.add_file(target_path, f.read(), mode)
    for spec in args.symlink:
        builder.add_symlink(*spec.split("=", 1))
    for spec in args.links:
        path, _, list_file = spec.partition("=")
        names = builder.inodes[builder.ensure_dir(os.path.dirname(path))].entries
        with open(list_file) as f:
            for name in f.read().split():
                if name not in names:
                    builder.add_symlink(os.path.join(os.path.dirname(path), name), os.path.basename(path))
    for spec in args.mode:
        path, _, bits = spec.partition("=")
        ino = ROOT_INO
        for part in filter(None, path.split("/")):
            ino = builder.inodes[ino].entries[part]
        node = builder.inodes[ino]
        node.mode = (node.mode & 0o170000) | int(bits, 8)

    builder.finalize(args.output)
    used_mb = builder.next_block * BLOCK_SIZE / (1024 * 1024)
    print(f"Built vFS v4 image: {args.output} ({used_mb:.0f} of {args.size_mb} MiB used, "
          f"{len(builder.inodes) - 1} inodes, journal={builder.journal_blocks} blocks)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
