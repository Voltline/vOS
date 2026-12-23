// FILE: kernel/fs/vfs_disk.c
// Persistent vFS v1 filesystem driver over VirtIO-blk (4 KiB blocks)

#include "vfs_disk.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"
#include "vfs.h"
#include "virtio.h"

static struct vfs_superblock sb;
static uint8_t blk_bitmap[VFS_DISK_BLOCK_SIZE];
static struct vfs_disk_inode inode_table[VFS_DISK_INODE_COUNT];
static struct vnode *vnode_cache[VFS_DISK_INODE_COUNT];

static const struct vnode_ops vfs_disk_file_ops;
static const struct vnode_ops vfs_disk_dir_ops;

static size_t disk_strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static int flush_bitmap(void)
{
    return virtio_blk_write_block(sb.bitmap_block, blk_bitmap);
}

static int flush_inode(uint32_t ino)
{
    if (ino == 0 || ino >= sb.inode_count) {
        return -EINVAL;
    }
    uint32_t inodes_per_blk = VFS_DISK_BLOCK_SIZE / sizeof(struct vfs_disk_inode);
    uint32_t blk_idx = ino / inodes_per_blk;
    return virtio_blk_write_block(sb.inode_start_block + blk_idx,
                                  &inode_table[blk_idx * inodes_per_blk]);
}

static uint32_t alloc_disk_block(void)
{
    for (uint32_t b = sb.data_start_block; b < sb.total_blocks; b++) {
        if (!(blk_bitmap[b / 8] & (uint8_t)(1U << (b % 8)))) {
            blk_bitmap[b / 8] |= (uint8_t)(1U << (b % 8));
            flush_bitmap();
            uint8_t *zero = (uint8_t *)kzalloc(VFS_DISK_BLOCK_SIZE);
            virtio_blk_write_block(b, zero);
            kfree(zero);
            return b;
        }
    }
    return 0;
}

static void free_disk_block(uint32_t b)
{
    if (b >= sb.data_start_block && b < sb.total_blocks) {
        blk_bitmap[b / 8] &= (uint8_t)~(1U << (b % 8));
        flush_bitmap();
    }
}

static uint32_t alloc_disk_inode(uint16_t type, uint16_t mode)
{
    for (uint32_t ino = 2; ino < sb.inode_count; ino++) {
        if (inode_table[ino].type == VFS_DISK_TYPE_FREE) {
            memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
            inode_table[ino].type = type;
            inode_table[ino].mode = mode;
            flush_inode(ino);
            return ino;
        }
    }
    return 0;
}

static struct vnode *get_disk_vnode(uint32_t ino)
{
    if (ino == 0 || ino >= sb.inode_count) {
        return NULL;
    }
    if (inode_table[ino].type == VFS_DISK_TYPE_FREE) {
        return NULL;
    }
    if (vnode_cache[ino]) {
        vnode_cache[ino]->size = inode_table[ino].size;
        return vnode_cache[ino];
    }

    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    vn->ino = ino;
    vn->size = inode_table[ino].size;
    vn->priv = (void *)(uintptr_t)ino;
    vn->refcount = 1;

    if (inode_table[ino].type == VFS_DISK_TYPE_DIR) {
        vn->type = VNODE_DIR;
        vn->mode = S_IFDIR | inode_table[ino].mode;
        vn->ops = &vfs_disk_dir_ops;
    } else {
        vn->type = VNODE_FILE;
        vn->mode = S_IFREG | inode_table[ino].mode;
        vn->ops = &vfs_disk_file_ops;
    }

    vnode_cache[ino] = vn;
    return vn;
}

// Resolve logical block index `lbn` of inode `ino`. If `create` is true, allocates blocks on demand.
static uint32_t inode_get_block(uint32_t ino, uint32_t lbn, bool create)
{
    struct vfs_disk_inode *di = &inode_table[ino];

    if (lbn < VFS_DISK_DIRECT_BLOCKS) {
        if (di->direct[lbn] == 0 && create) {
            di->direct[lbn] = alloc_disk_block();
            flush_inode(ino);
        }
        return di->direct[lbn];
    }

    uint32_t ind_idx = lbn - VFS_DISK_DIRECT_BLOCKS;
    uint32_t ptrs_per_blk = VFS_DISK_BLOCK_SIZE / sizeof(uint32_t);
    if (ind_idx >= ptrs_per_blk) {
        return 0;
    }

    if (di->indirect == 0) {
        if (!create) {
            return 0;
        }
        di->indirect = alloc_disk_block();
        if (di->indirect == 0) {
            return 0;
        }
        flush_inode(ino);
    }

    uint32_t *ind_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
    if (virtio_blk_read_block(di->indirect, ind_buf) != 0) {
        kfree(ind_buf);
        return 0;
    }

    uint32_t phys = ind_buf[ind_idx];
    if (phys == 0 && create) {
        phys = alloc_disk_block();
        if (phys != 0) {
            ind_buf[ind_idx] = phys;
            virtio_blk_write_block(di->indirect, ind_buf);
        }
    }
    kfree(ind_buf);
    return phys;
}

static ssize_t disk_file_read(struct vnode *vn, size_t offset, void *buf, size_t len)
{
    uint32_t ino = (uint32_t)(uintptr_t)vn->priv;
    struct vfs_disk_inode *di = &inode_table[ino];
    if (offset >= di->size) {
        return 0;
    }

    size_t avail = di->size - offset;
    size_t to_read = (len < avail) ? len : avail;
    uint8_t *dst = (uint8_t *)buf;
    uint8_t *blk_buf = (uint8_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
    size_t done = 0;

    while (done < to_read) {
        size_t pos = offset + done;
        uint32_t lbn = (uint32_t)(pos / VFS_DISK_BLOCK_SIZE);
        size_t blk_off = pos % VFS_DISK_BLOCK_SIZE;
        size_t chunk = VFS_DISK_BLOCK_SIZE - blk_off;
        if (chunk > to_read - done) {
            chunk = to_read - done;
        }

        uint32_t pbn = inode_get_block(ino, lbn, false);
        if (pbn == 0) {
            memset(dst + done, 0, chunk);
        } else {
            if (virtio_blk_read_block(pbn, blk_buf) != 0) {
                kfree(blk_buf);
                return done > 0 ? (ssize_t)done : -EIO;
            }
            memcpy(dst + done, blk_buf + blk_off, chunk);
        }
        done += chunk;
    }

    kfree(blk_buf);
    return (ssize_t)done;
}

static ssize_t disk_file_write(struct vnode *vn, size_t offset, const void *buf, size_t len)
{
    uint32_t ino = (uint32_t)(uintptr_t)vn->priv;
    struct vfs_disk_inode *di = &inode_table[ino];
    if (len == 0) {
        return 0;
    }

    const uint8_t *src = (const uint8_t *)buf;
    uint8_t *blk_buf = (uint8_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
    size_t done = 0;

    while (done < len) {
        size_t pos = offset + done;
        uint32_t lbn = (uint32_t)(pos / VFS_DISK_BLOCK_SIZE);
        size_t blk_off = pos % VFS_DISK_BLOCK_SIZE;
        size_t chunk = VFS_DISK_BLOCK_SIZE - blk_off;
        if (chunk > len - done) {
            chunk = len - done;
        }

        uint32_t pbn = inode_get_block(ino, lbn, true);
        if (pbn == 0) {
            kfree(blk_buf);
            return done > 0 ? (ssize_t)done : -ENOMEM;
        }

        if (blk_off != 0 || chunk < VFS_DISK_BLOCK_SIZE) {
            if (virtio_blk_read_block(pbn, blk_buf) != 0) {
                kfree(blk_buf);
                return done > 0 ? (ssize_t)done : -EIO;
            }
        }
        memcpy(blk_buf + blk_off, src + done, chunk);
        if (virtio_blk_write_block(pbn, blk_buf) != 0) {
            kfree(blk_buf);
            return done > 0 ? (ssize_t)done : -EIO;
        }
        done += chunk;
    }

    kfree(blk_buf);
    if (offset + done > di->size) {
        di->size = (uint32_t)(offset + done);
        vn->size = di->size;
        flush_inode(ino);
    }
    return (ssize_t)done;
}

static int disk_file_truncate(struct vnode *vn, size_t new_size)
{
    if (new_size != 0) {
        return -EINVAL;
    }
    uint32_t ino = (uint32_t)(uintptr_t)vn->priv;
    struct vfs_disk_inode *di = &inode_table[ino];

    for (uint32_t i = 0; i < VFS_DISK_DIRECT_BLOCKS; i++) {
        if (di->direct[i]) {
            free_disk_block(di->direct[i]);
            di->direct[i] = 0;
        }
    }
    if (di->indirect) {
        uint32_t *ind_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
        if (virtio_blk_read_block(di->indirect, ind_buf) == 0) {
            uint32_t ptrs = VFS_DISK_BLOCK_SIZE / sizeof(uint32_t);
            for (uint32_t i = 0; i < ptrs; i++) {
                if (ind_buf[i]) {
                    free_disk_block(ind_buf[i]);
                }
            }
        }
        kfree(ind_buf);
        free_disk_block(di->indirect);
        di->indirect = 0;
    }

    di->size = 0;
    vn->size = 0;
    flush_inode(ino);
    return 0;
}

static struct vnode *disk_dir_lookup(struct vnode *dir, const char *name)
{
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return dir;
    }
    uint32_t dir_ino = (uint32_t)(uintptr_t)dir->priv;
    struct vfs_disk_inode *di = &inode_table[dir_ino];
    size_t count = di->size / sizeof(struct vfs_disk_dirent);

    struct vfs_disk_dirent de;
    for (size_t i = 0; i < count; i++) {
        if (disk_file_read(dir, i * sizeof(de), &de, sizeof(de)) != (ssize_t)sizeof(de)) {
            break;
        }
        if (de.ino != 0 && strcmp(de.name, name) == 0) {
            return get_disk_vnode(de.ino);
        }
    }
    return NULL;
}

static struct vnode *disk_dir_create(struct vnode *dir, const char *name, enum vnode_type type)
{
    uint16_t dtype = (type == VNODE_DIR) ? VFS_DISK_TYPE_DIR : VFS_DISK_TYPE_FILE;
    uint16_t mode = (type == VNODE_DIR) ? 0755 : 0644;
    uint32_t child_ino = alloc_disk_inode(dtype, mode);
    if (child_ino == 0) {
        return NULL;
    }

    struct vfs_disk_dirent de;
    memset(&de, 0, sizeof(de));
    de.ino = child_ino;
    size_t nlen = disk_strlen(name);
    if (nlen >= VFS_DISK_NAME_MAX) {
        nlen = VFS_DISK_NAME_MAX - 1;
    }
    memcpy(de.name, name, nlen);
    de.name[nlen] = '\0';

    uint32_t dir_ino = (uint32_t)(uintptr_t)dir->priv;
    size_t append_off = inode_table[dir_ino].size;
    if (disk_file_write(dir, append_off, &de, sizeof(de)) != (ssize_t)sizeof(de)) {
        return NULL;
    }
    return get_disk_vnode(child_ino);
}

static ssize_t disk_dir_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    uint32_t dir_ino = (uint32_t)(uintptr_t)dir->priv;
    struct vfs_disk_inode *di = &inode_table[dir_ino];
    size_t total_entries = di->size / sizeof(struct vfs_disk_dirent);

    uint8_t *out = (uint8_t *)buf;
    size_t written = 0;
    struct vfs_disk_dirent de;

    for (size_t idx = *offset; idx < total_entries; idx++) {
        if (disk_file_read(dir, idx * sizeof(de), &de, sizeof(de)) != (ssize_t)sizeof(de)) {
            break;
        }
        if (de.ino == 0) {
            *offset = idx + 1;
            continue;
        }
        size_t name_len = disk_strlen(de.name);
        size_t reclen = align_up(offsetof(struct linux_dirent64, d_name) + name_len + 1, 8);
        if (written + reclen > len) {
            break;
        }
        struct linux_dirent64 *lde = (struct linux_dirent64 *)(out + written);
        lde->d_ino = de.ino;
        lde->d_off = (int64_t)(idx + 1);
        lde->d_reclen = (uint16_t)reclen;
        lde->d_type = (inode_table[de.ino].type == VFS_DISK_TYPE_DIR) ? DT_DIR : DT_REG;
        memcpy(lde->d_name, de.name, name_len + 1);
        written += reclen;
        *offset = idx + 1;
    }

    return (ssize_t)written;
}

static const struct vnode_ops vfs_disk_file_ops = {
    .read = disk_file_read,
    .write = disk_file_write,
    .truncate = disk_file_truncate,
};

static const struct vnode_ops vfs_disk_dir_ops = {
    .lookup = disk_dir_lookup,
    .create = disk_dir_create,
    .getdents64 = disk_dir_getdents64,
};

struct vnode *vfs_disk_mount(void)
{
    uint8_t *blk0 = (uint8_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
    if (virtio_blk_read_block(0, blk0) != 0) {
        kfree(blk0);
        return NULL;
    }

    memcpy(&sb, blk0, sizeof(sb));
    kfree(blk0);

    if (sb.magic != VFS_DISK_MAGIC || sb.version != VFS_DISK_VERSION ||
        sb.block_size != VFS_DISK_BLOCK_SIZE || sb.inode_count != VFS_DISK_INODE_COUNT) {
        printf("[DISK] invalid vFS superblock (magic=%x version=%u)\n", sb.magic, sb.version);
        return NULL;
    }

    if (virtio_blk_read_block(sb.bitmap_block, blk_bitmap) != 0) {
        return NULL;
    }

    uint32_t inode_blocks = (sb.inode_count * sizeof(struct vfs_disk_inode)) / VFS_DISK_BLOCK_SIZE;
    uint32_t inodes_per_blk = VFS_DISK_BLOCK_SIZE / sizeof(struct vfs_disk_inode);
    for (uint32_t i = 0; i < inode_blocks; i++) {
        if (virtio_blk_read_block(sb.inode_start_block + i,
                                  &inode_table[i * inodes_per_blk]) != 0) {
            return NULL;
        }
    }

    memset(vnode_cache, 0, sizeof(vnode_cache));
    return get_disk_vnode(VFS_DISK_ROOT_INO);
}
