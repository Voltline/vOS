// FILE: kernel/include/vfs_disk.h
// On-disk layout of the persistent vFS v5 file system (4 KiB blocks, ordered metadata journal,
// feature bits, and home-location metadata CRC32 checksum table; v3/v4 remain mountable)
//
//   block 0                 superblock
//   journal_start..         metadata journal (first block = vfs_j_super, rest = ring)
//   bitmap_start..          block allocation bitmap
//   inode_start..           inode table
//   csum_start..            metadata checksum table (v5 with VFS_RO_COMPAT_META_CSUM)
//   data_start..            data

#pragma once

#include "common.h"

#define VFS_DISK_MAGIC         0x35534656U // "VFS5"
#define VFS_DISK_VERSION       5U
#define VFS_DISK_MAGIC_V5      0x35534656U // "VFS5"
#define VFS_DISK_VERSION_V5    5U
#define VFS_DISK_MAGIC_V4      0x34534656U // "VFS4" (legacy fallback)
#define VFS_DISK_VERSION_V4    4U
#define VFS_DISK_MAGIC_V3      0x33534656U // "VFS3" (legacy fallback)
#define VFS_DISK_VERSION_V3    3U
#define VFS_DISK_BLOCK_SIZE    4096U
#define VFS_DISK_DIRECT_BLOCKS 12U
#define VFS_DISK_ROOT_INO      1U

// Feature bitmasks (v5 superblock)
#define VFS_COMPAT_SUPPORTED      0U
#define VFS_RO_COMPAT_META_CSUM   (1U << 0)
#define VFS_RO_COMPAT_SUPPORTED   VFS_RO_COMPAT_META_CSUM
#define VFS_INCOMPAT_JOURNAL      (1U << 0)
#define VFS_INCOMPAT_SUPPORTED    VFS_INCOMPAT_JOURNAL

// Per-inode feature flags (v5 inode.ino_flags)
#define VFS_INO_FLAG_EXTENTS      (1U << 0)
#define VFS_INO_FLAG_INLINE       (1U << 1)
#define VFS_INO_FLAG_REFLINK      (1U << 2)

// Ordered metadata journal (IEEE 802.3 CRC32)
#define VFS_J_MAGIC            0x4C4E524AU // "JRNL"
#define VFS_J_VERSION          1U
#define VFS_J_HDR_MAGIC        0x44484A56U // "VJHD"
#define VFS_J_CMT_MAGIC        0x4D434A56U // "VJCM"
#define VFS_J_MAX_BLOCKS       256U

struct vfs_superblock {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t bitmap_start;
    uint32_t bitmap_blocks;
    uint32_t inode_start;
    uint32_t inode_blocks;
    uint32_t data_start;
    uint32_t journal_start;
    uint32_t journal_blocks;
    // v5 extension (zeroed on v3/v4)
    uint32_t compat_features;
    uint32_t ro_compat_features;
    uint32_t incompat_features;
    uint32_t csum_start;
    uint32_t csum_blocks;
    uint32_t sb_crc32; // CRC32 over full 4 KiB block 0 with sb_crc32==0
} __attribute__((packed));

struct vfs_j_super {
    uint32_t magic;
    uint32_t version;
    uint32_t ring_blocks;
    uint32_t head;
    uint64_t start_seq;
    uint32_t crc32; // CRC32 over first 24 bytes
} __attribute__((packed));

struct vfs_j_desc {
    uint32_t magic;
    uint32_t count;
    uint64_t seq;
    uint32_t crc32; // CRC32 with crc32==0 over this 4 KiB block + `count` 4 KiB payload blocks
    uint32_t reserved;
    uint32_t target_blocks[VFS_J_MAX_BLOCKS];
} __attribute__((packed));

struct vfs_j_commit {
    uint32_t magic;
    uint32_t count;
    uint64_t seq;
    uint32_t data_crc32; // Must match desc.crc32
    uint32_t crc32;      // CRC32 over first 20 bytes
} __attribute__((packed));

// 128 bytes. mode == 0 marks a free inode; an inode with mode != 0 and nlink == 0 was deleted
// while open and is reclaimed at the next mount.
struct vfs_disk_inode {
    uint16_t mode; // Type and permission bits
    uint16_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t blocks; // Allocated blocks, including indirect ones
    uint64_t size;
    uint64_t atime; // Nanoseconds since the epoch
    uint64_t mtime;
    uint64_t ctime;
    uint32_t direct[VFS_DISK_DIRECT_BLOCKS];
    uint32_t indirect;
    uint32_t double_indirect;
    uint32_t rdev;      // Device number for VNODE_CHARDEV (formerly reserved[0])
    uint32_t ino_flags; // Per-inode feature flags (VFS_INO_FLAG_*)
    uint32_t reserved[4];
} __attribute__((packed));

// Directory entries are packed into blocks and never cross a block boundary. The records of a
// block always cover it completely; ino == 0 marks unused space.
struct vfs_disk_dirent {
    uint32_t ino;
    uint16_t rec_len; // Multiple of 4
    uint8_t name_len;
    uint8_t reserved;
    char name[];
} __attribute__((packed));

#define VFS_DISK_DIRENT_SIZE(name_len) align_up(sizeof(struct vfs_disk_dirent) + (name_len), 4UL)

struct vnode;

// Mount vFS from the active VirtIO-blk device and return its root vnode (NULL on failure).
struct vnode *vfs_disk_mount(void);

// Nested metadata transaction boundaries (caller holds fs_mutex).
void vfs_disk_tx_begin(void);
void vfs_disk_tx_end(void);

// Flush dirty data blocks, commit pending metadata transaction to the journal (caller holds fs_mutex).
int vfs_disk_commit(void);

// Commit pending transaction and checkpoint all journaled metadata to home blocks (caller holds fs_mutex).
int vfs_disk_sync_all(void);

// Mounted on-disk version (3, 4, or 5).
uint32_t vfs_disk_version(void);

// Format /proc/vos/fs status text.
size_t vfs_disk_proc_status(char *buf, size_t max);
