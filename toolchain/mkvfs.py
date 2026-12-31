#!/usr/bin/env python3
"""Pack host files into a vFS v4 disk image (4 KiB blocks, ordered metadata journal)."""

import argparse
import os
import struct
import sys
import time
import zlib

MAGIC_V4 = 0x34534656  # "VFS4"
MAGIC_V5 = 0x35534656  # "VFS5"
VERSION_V4 = 4
VERSION_V5 = 5
RO_COMPAT_META_CSUM = 1 << 0
INCOMPAT_JOURNAL = 1 << 0
INCOMPAT_EXTENTS = 1 << 1
INCOMPAT_REFLINK = 1 << 2
INO_FLAG_EXTENTS = 1 << 0
EXT_MAGIC = 0xF30A5655
EXT_INLINE_MAX = 3
EXT_BLOCK_MAX = 255
J_MAGIC = 0x4C4E524A  # "JRNL"
J_VERSION = 1
BLOCK_SIZE = 4096
INODE_SIZE = 128
DIRECT_BLOCKS = 12
PTRS_PER_BLOCK = BLOCK_SIZE // 4
REFCNTS_PER_BLOCK = BLOCK_SIZE // 2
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
        self.rdev = 0
        self.ino_flags = 0
        self.ext_root: bytes | None = None
        self.entries: dict[str, int] = {}


class VfsImageBuilder:
    def __init__(self, total_blocks: int, inode_count: int, version: int = VERSION_V5):
        self.version = version
        self.total_blocks = total_blocks
        self.inode_count = inode_count
        self.data = bytearray(total_blocks * BLOCK_SIZE)
        self.journal_start = 1
        self.journal_blocks = min(256, max(16, total_blocks // 32))
        self.bitmap_start = self.journal_start + self.journal_blocks
        self.bitmap_blocks = -(-total_blocks // (BLOCK_SIZE * 8))
        self.inode_start = self.bitmap_start + self.bitmap_blocks
        self.inode_blocks = -(-inode_count * INODE_SIZE // BLOCK_SIZE)
        if version == VERSION_V5:
            self.csum_start = self.inode_start + self.inode_blocks
            self.csum_blocks = -(-total_blocks // PTRS_PER_BLOCK)
            self.refcnt_start = self.csum_start + self.csum_blocks
            self.refcnt_blocks = -(-total_blocks // REFCNTS_PER_BLOCK)
            self.data_start = self.refcnt_start + self.refcnt_blocks
        else:
            self.csum_start = 0
            self.csum_blocks = 0
            self.refcnt_start = 0
            self.refcnt_blocks = 0
            self.data_start = self.inode_start + self.inode_blocks
        self.next_block = self.data_start
        self.meta_blocks: set[int] = set()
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
        blk = self._alloc_block(node, struct.pack(f"<{len(ptrs)}I", *ptrs))
        self.meta_blocks.add(blk)
        return blk

    def _pack_extents(self, node: Inode, ptrs: list[int]) -> None:
        runs: list[tuple[int, int, int]] = []
        for lbn, pbn in enumerate(ptrs):
            if runs and runs[-1][0] + runs[-1][1] == lbn and runs[-1][2] + runs[-1][1] == pbn:
                s, ln, p = runs[-1]
                runs[-1] = (s, ln + 1, p)
            else:
                runs.append((lbn, 1, pbn))

        node.ino_flags |= INO_FLAG_EXTENTS
        if len(runs) <= EXT_INLINE_MAX:
            buf = bytearray(56)
            struct.pack_into("<IHH", buf, 0, EXT_MAGIC, len(runs), 0)
            for i, (lbn, ln, pbn) in enumerate(runs):
                struct.pack_into("<IIQ", buf, 8 + i * 16, lbn, ln, pbn)
            node.ext_root = bytes(buf)
            return

        # Build depth-1 leaf blocks (up to 255 extents each).
        leaf_entries: list[tuple[int, int]] = []
        for i in range(0, len(runs), EXT_BLOCK_MAX):
            chunk = runs[i : i + EXT_BLOCK_MAX]
            lbuf = bytearray(BLOCK_SIZE)
            struct.pack_into("<IHH", lbuf, 0, EXT_MAGIC, len(chunk), 0)
            for j, (lbn, ln, pbn) in enumerate(chunk):
                struct.pack_into("<IIQ", lbuf, 8 + j * 16, lbn, ln, pbn)
            lblk = self._alloc_block(node, bytes(lbuf))
            self.meta_blocks.add(lblk)
            leaf_entries.append((chunk[0][0], lblk))

        if len(leaf_entries) <= EXT_INLINE_MAX:
            buf = bytearray(56)
            struct.pack_into("<IHH", buf, 0, EXT_MAGIC, len(leaf_entries), 1)
            for i, (lbn, blk) in enumerate(leaf_entries):
                struct.pack_into("<IIQ", buf, 8 + i * 16, lbn, 0, blk)
            node.ext_root = bytes(buf)
            return

        # Build depth-2 index blocks if needed.
        idx_entries: list[tuple[int, int]] = []
        for i in range(0, len(leaf_entries), EXT_BLOCK_MAX):
            chunk = leaf_entries[i : i + EXT_BLOCK_MAX]
            ibuf = bytearray(BLOCK_SIZE)
            struct.pack_into("<IHH", ibuf, 0, EXT_MAGIC, len(chunk), 1)
            for j, (lbn, blk) in enumerate(chunk):
                struct.pack_into("<IIQ", ibuf, 8 + j * 16, lbn, 0, blk)
            iblk = self._alloc_block(node, bytes(ibuf))
            self.meta_blocks.add(iblk)
            idx_entries.append((chunk[0][0], iblk))
        if len(idx_entries) > EXT_INLINE_MAX:
            raise SystemExit("mkvfs: file exceeds depth-2 extent tree capacity")
        buf = bytearray(56)
        struct.pack_into("<IHH", buf, 0, EXT_MAGIC, len(idx_entries), 2)
        for i, (lbn, blk) in enumerate(idx_entries):
            struct.pack_into("<IIQ", buf, 8 + i * 16, lbn, 0, blk)
        node.ext_root = bytes(buf)

    def _write_data(self, node: Inode, payload: bytes, is_meta: bool = False) -> None:
        node.size = len(payload)
        ptrs = [
            self._alloc_block(node, payload[off : off + BLOCK_SIZE])
            for off in range(0, len(payload), BLOCK_SIZE)
        ]
        if is_meta:
            self.meta_blocks.update(ptrs)
        if self.version == VERSION_V5 and (node.mode & 0o170000) == S_IFREG:
            self._pack_extents(node, ptrs)
            return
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
                self._write_data(node, self._pack_dir(node.entries), is_meta=True)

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
            if node.ext_root is not None:
                packed = (
                    struct.pack("<HHIIIQQQ", node.mode, node.nlink, node.uid, node.gid, node.blocks, node.size, now, now)
                    + struct.pack("<Q", now)
                    + node.ext_root
                    + struct.pack("<II16x", node.rdev, node.ino_flags)
                )
            else:
                packed = struct.pack(
                    "<HHIIIQQQQ12IIIII16x", node.mode, node.nlink, node.uid, node.gid, node.blocks, node.size,
                    now, now, now, *node.direct, node.indirect, node.double_indirect, node.rdev, node.ino_flags,
                )
            off = self.inode_start * BLOCK_SIZE + ino * INODE_SIZE
            self.data[off : off + INODE_SIZE] = packed

        if self.version == VERSION_V5:
            refcnt_table = bytearray(self.refcnt_blocks * BLOCK_SIZE)
            for b in range(self.data_start, self.next_block):
                struct.pack_into("<H", refcnt_table, b * 2, 1)
            roff = self.refcnt_start * BLOCK_SIZE
            self.data[roff : roff + len(refcnt_table)] = refcnt_table

            csum_table = bytearray(self.csum_blocks * BLOCK_SIZE)
            meta_all = set(self.meta_blocks)
            meta_all.update(range(self.bitmap_start, self.bitmap_start + self.bitmap_blocks))
            meta_all.update(range(self.inode_start, self.inode_start + self.inode_blocks))
            meta_all.update(range(self.refcnt_start, self.refcnt_start + self.refcnt_blocks))
            for blk in meta_all:
                boff = blk * BLOCK_SIZE
                crc = zlib.crc32(self.data[boff : boff + BLOCK_SIZE]) & 0xFFFFFFFF
                struct.pack_into("<I", csum_table, blk * 4, crc)
            coff = self.csum_start * BLOCK_SIZE
            self.data[coff : coff + len(csum_table)] = csum_table

            incompat = INCOMPAT_JOURNAL | INCOMPAT_EXTENTS | INCOMPAT_REFLINK
            superblock = struct.pack(
                "<20I", MAGIC_V5, VERSION_V5, BLOCK_SIZE, self.total_blocks, self.inode_count,
                self.bitmap_start, self.bitmap_blocks, self.inode_start, self.inode_blocks,
                self.data_start, self.journal_start, self.journal_blocks,
                0, RO_COMPAT_META_CSUM, incompat, self.csum_start, self.csum_blocks, 0,
                self.refcnt_start, self.refcnt_blocks,
            )
            self.data[: len(superblock)] = superblock
            sb_crc = zlib.crc32(self.data[:BLOCK_SIZE]) & 0xFFFFFFFF
            struct.pack_into("<I", self.data, 68, sb_crc)
        else:
            superblock = struct.pack(
                "<12I", MAGIC_V4, VERSION_V4, BLOCK_SIZE, self.total_blocks, self.inode_count,
                self.bitmap_start, self.bitmap_blocks, self.inode_start, self.inode_blocks,
                self.data_start, self.journal_start, self.journal_blocks,
            )
            self.data[: len(superblock)] = superblock

        os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
        with open(out_path, "wb") as f:
            f.write(self.data)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build a vFS v5 (or v4) disk image for vOS.")
    parser.add_argument("-o", "--output", required=True, help="output disk image path")
    parser.add_argument("--size-mb", type=int, default=16, help="disk size in MiB")
    parser.add_argument("--inodes", type=int, default=8192, help="maximum number of files")
    parser.add_argument("--version", type=int, choices=(4, 5), default=5, help="on-disk vFS version (default: 5)")
    parser.add_argument("--file", action="append", default=[], metavar="DST=SRC",
                        help="add host file SRC as DST; files in a bin or sbin directory are executable")
    parser.add_argument("--tree", action="append", default=[], metavar="DST=DIR",
                        help="add the files below host directory DIR to DST")
    parser.add_argument("--links", action="append", default=[], metavar="PATH=LIST",
                        help="link every name in the host file LIST, next to PATH, to PATH; "
                             "names that exist already are left alone")
    parser.add_argument("--symlink", action="append", default=[], metavar="DST=TARGET",
                        help="add a symbolic link")
    parser.add_argument("--override", action="append", default=[], metavar="DST=SRC",
                        help="the file DST, added by --file or --tree, gets host file SRC's contents instead "
                             "(for builds that change a default, such as an app's own Dock entry)")
    parser.add_argument("--mode", action="append", default=[], metavar="PATH=OCTAL",
                        help="set the permission bits of a file added earlier (e.g. 4755 for set-user-ID)")
    parser.add_argument("--owner", action="append", default=[], metavar="PATH=UID:GID",
                        help="set the owner and group of a file added earlier (e.g. 0:5 for the tty group)")
    args = parser.parse_args()

    builder = VfsImageBuilder(args.size_mb * 1024 * 1024 // BLOCK_SIZE, args.inodes, version=args.version)
    for path in ("/bin", "/dev", "/etc", "/home", "/proc", "/run", "/sbin", "/tmp", "/usr"):
        builder.ensure_dir(path)
    builder.ensure_dir("/root", 0o700)
    # A home directory for the regular user in /etc/passwd
    home = builder.inodes[builder.ensure_dir("/home/vos")]
    home.uid = home.gid = 1000

    overrides = {}
    for spec in args.override:
        dst, _, src = spec.partition("=")
        overrides[os.path.normpath(dst)] = src

    def source(dst: str, src: str) -> str:
        return overrides.pop(os.path.normpath(dst), src)

    for spec in args.file:
        dst, _, src = spec.partition("=")
        with open(source(dst, src), "rb") as f:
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
                    with open(source(target_path, host), "rb") as f:
                        mode = 0o755 if os.access(host, os.X_OK) else 0o644 # Programs stay executable
                        builder.add_file(target_path, f.read(), mode)
    if overrides:
        raise SystemExit(f"mkvfs: --override of files not on the image: {', '.join(sorted(overrides))}")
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
    for spec in args.owner:
        path, _, ids = spec.partition("=")
        ino = ROOT_INO
        for part in filter(None, path.split("/")):
            ino = builder.inodes[ino].entries[part]
        uid, _, gid = ids.partition(":")
        builder.inodes[ino].uid = int(uid)
        builder.inodes[ino].gid = int(gid)

    builder.finalize(args.output)
    used_mb = builder.next_block * BLOCK_SIZE / (1024 * 1024)
    print(f"Built vFS v{args.version} image: {args.output} ({used_mb:.0f} of {args.size_mb} MiB used, "
          f"{len(builder.inodes) - 1} inodes, journal={builder.journal_blocks} blocks)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
