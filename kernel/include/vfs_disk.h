// FILE: kernel/include/vfs_disk.h
// On-disk layout of the persistent vFS v3 file system (4 KiB blocks)
//
//   block 0                 superblock
//   bitmap_start..          block allocation bitmap
//   inode_start..           inode table
//   data_start..            data

#pragma once

#include "common.h"

#define VFS_DISK_MAGIC         0x33534656U // "VFS3"
#define VFS_DISK_VERSION       3U
#define VFS_DISK_BLOCK_SIZE    4096U
#define VFS_DISK_DIRECT_BLOCKS 12U
#define VFS_DISK_ROOT_INO      1U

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
