// FILE: kernel/include/vfs_disk.h
// On-disk layout of the persistent vFS v4 file system (4 KiB blocks, ordered metadata journal)
//
//   block 0                 superblock
//   journal_start..         metadata journal (first block = vfs_j_super, rest = ring)
//   bitmap_start..          block allocation bitmap
//   inode_start..           inode table
//   data_start..            data

#pragma once

#include "common.h"

#define VFS_DISK_MAGIC         0x34534656U // "VFS4"
#define VFS_DISK_VERSION       4U
#define VFS_DISK_MAGIC_V3      0x33534656U // "VFS3" (legacy fallback)
#define VFS_DISK_VERSION_V3    3U
#define VFS_DISK_BLOCK_SIZE    4096U
#define VFS_DISK_DIRECT_BLOCKS 12U
#define VFS_DISK_ROOT_INO      1U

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
    uint32_t reserved[6];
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

// Mounted on-disk version (3 or 4).
uint32_t vfs_disk_version(void);

// Format /proc/vos/fs status text.
size_t vfs_disk_proc_status(char *buf, size_t max);
