// FILE: kernel/include/vfs_disk.h
// vFS v1 persistent on-disk filesystem format (4 KiB blocks over VirtIO-blk)

#pragma once

#include "common.h"

#define VFS_DISK_MAGIC         0x31534656U // "VFS1"
#define VFS_DISK_VERSION       1U
#define VFS_DISK_BLOCK_SIZE    4096U
#define VFS_DISK_INODE_COUNT   256U
#define VFS_DISK_DIRECT_BLOCKS 12U
#define VFS_DISK_ROOT_INO      1U
#define VFS_DISK_NAME_MAX      60U

#define VFS_DISK_TYPE_FREE 0U
#define VFS_DISK_TYPE_FILE 1U
#define VFS_DISK_TYPE_DIR  2U

struct vfs_superblock {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t bitmap_block;
    uint32_t inode_start_block;
    uint32_t data_start_block;
} __attribute__((packed));

// 64 bytes per inode -> 64 inodes per 4 KiB block -> 4 blocks for 256 inodes
struct vfs_disk_inode {
    uint16_t type;
    uint16_t mode;
    uint32_t size;
    uint32_t direct[VFS_DISK_DIRECT_BLOCKS];
    uint32_t indirect;
    uint32_t _pad;
} __attribute__((packed));

// 64 bytes per directory entry -> 64 entries per 4 KiB directory block
struct vfs_disk_dirent {
    uint32_t ino;
    char name[VFS_DISK_NAME_MAX];
} __attribute__((packed));

struct vnode;

// Mount vFS from the active VirtIO-blk device and return its root vnode (NULL on failure).
struct vnode *vfs_disk_mount(void);
