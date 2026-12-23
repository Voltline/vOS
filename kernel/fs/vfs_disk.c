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
static struct vfs_disk_inode inode_table[VFS_DISK_MAX_INODES];
static struct vnode *vnode_cache[VFS_DISK_MAX_INODES];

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

static void free_disk_inode_blocks(uint32_t ino)
{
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
    if (di->double_indirect) {
        uint32_t ptrs = VFS_DISK_BLOCK_SIZE / sizeof(uint32_t);
        uint32_t *dind_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
        uint32_t *sub_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
        if (virtio_blk_read_block(di->double_indirect, dind_buf) == 0) {
            for (uint32_t i = 0; i < ptrs; i++) {
                if (!dind_buf[i]) {
                    continue;
                }
                if (virtio_blk_read_block(dind_buf[i], sub_buf) == 0) {
                    for (uint32_t j = 0; j < ptrs; j++) {
                        if (sub_buf[j]) {
                            free_disk_block(sub_buf[j]);
                        }
                    }
                }
                free_disk_block(dind_buf[i]);
            }
        }
        kfree(sub_buf);
        kfree(dind_buf);
        free_disk_block(di->double_indirect);
        di->double_indirect = 0;
    }
}

static void free_disk_inode(uint32_t ino)
{
    if (ino < 2 || ino >= sb.inode_count) {
        return;
    }
    free_disk_inode_blocks(ino);
    memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
    flush_inode(ino);

    struct vnode *vn = vnode_cache[ino];
    if (vn) {
        vnode_cache[ino] = NULL;
        vn->refcount--;
        if (vn->refcount <= 0) {
            kfree(vn);
        }
    }
}

static void disk_vnode_release(struct vnode *vn)
{
    if (!vn) {
        return;
    }
    uint32_t ino = (uint32_t)(uintptr_t)vn->priv;
    if (ino < sb.inode_count && vnode_cache[ino] == vn) {
        // Still cached; do not free while live on disk.
        return;
    }
    kfree(vn);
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
    if (ind_idx < ptrs_per_blk) {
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

    // Double-indirect block lookup (supports files up to 4 GiB)
    uint32_t dind_off = ind_idx - ptrs_per_blk;
    uint32_t outer_idx = dind_off / ptrs_per_blk;
    uint32_t inner_idx = dind_off % ptrs_per_blk;
    if (outer_idx >= ptrs_per_blk) {
        return 0;
    }

    if (di->double_indirect == 0) {
        if (!create) {
            return 0;
        }
        di->double_indirect = alloc_disk_block();
        if (di->double_indirect == 0) {
            return 0;
        }
        flush_inode(ino);
    }

    uint32_t *dind_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
    if (virtio_blk_read_block(di->double_indirect, dind_buf) != 0) {
        kfree(dind_buf);
        return 0;
    }

    uint32_t sub_blk = dind_buf[outer_idx];
    if (sub_blk == 0) {
        if (!create) {
            kfree(dind_buf);
            return 0;
        }
        sub_blk = alloc_disk_block();
        if (sub_blk == 0) {
            kfree(dind_buf);
            return 0;
        }
        dind_buf[outer_idx] = sub_blk;
        virtio_blk_write_block(di->double_indirect, dind_buf);
    }
    kfree(dind_buf);

    uint32_t *sub_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
    if (virtio_blk_read_block(sub_blk, sub_buf) != 0) {
        kfree(sub_buf);
        return 0;
    }

    uint32_t phys = sub_buf[inner_idx];
    if (phys == 0 && create) {
        phys = alloc_disk_block();
        if (phys != 0) {
            sub_buf[inner_idx] = phys;
            virtio_blk_write_block(sub_blk, sub_buf);
        }
    }
    kfree(sub_buf);
    return phys;
}

static ssize_t disk_file_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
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

static ssize_t disk_file_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)flags;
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
    uint32_t ptrs_per_blk = VFS_DISK_BLOCK_SIZE / sizeof(uint32_t);
    if (new_size > 0xffffffffUL) {
        return -EINVAL;
    }

    uint32_t ino = (uint32_t)(uintptr_t)vn->priv;
    struct vfs_disk_inode *di = &inode_table[ino];
    if (new_size == di->size) {
        return 0;
    }

    if (new_size == 0) {
        free_disk_inode_blocks(ino);
        di->size = 0;
        vn->size = 0;
        flush_inode(ino);
        return 0;
    }

    if (new_size < di->size) {
        uint32_t keep_blocks = (uint32_t)((new_size + VFS_DISK_BLOCK_SIZE - 1) / VFS_DISK_BLOCK_SIZE);
        size_t tail_off = new_size % VFS_DISK_BLOCK_SIZE;
        if (tail_off != 0) {
            uint32_t last_lbn = keep_blocks - 1;
            uint32_t pbn = inode_get_block(ino, last_lbn, false);
            if (pbn != 0) {
                uint8_t *blk_buf = (uint8_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
                if (virtio_blk_read_block(pbn, blk_buf) == 0) {
                    memset(blk_buf + tail_off, 0, VFS_DISK_BLOCK_SIZE - tail_off);
                    virtio_blk_write_block(pbn, blk_buf);
                }
                kfree(blk_buf);
            }
        }

        for (uint32_t i = keep_blocks; i < VFS_DISK_DIRECT_BLOCKS; i++) {
            if (di->direct[i]) {
                free_disk_block(di->direct[i]);
                di->direct[i] = 0;
            }
        }

        if (di->indirect) {
            uint32_t *ind_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
            if (virtio_blk_read_block(di->indirect, ind_buf) == 0) {
                uint32_t start_ind = (keep_blocks > VFS_DISK_DIRECT_BLOCKS)
                                         ? (keep_blocks - VFS_DISK_DIRECT_BLOCKS)
                                         : 0;
                bool modified = false;
                for (uint32_t i = start_ind; i < ptrs_per_blk; i++) {
                    if (ind_buf[i]) {
                        free_disk_block(ind_buf[i]);
                        ind_buf[i] = 0;
                        modified = true;
                    }
                }
                if (start_ind == 0) {
                    free_disk_block(di->indirect);
                    di->indirect = 0;
                } else if (modified) {
                    virtio_blk_write_block(di->indirect, ind_buf);
                }
            }
            kfree(ind_buf);
        }

        if (di->double_indirect) {
            uint32_t dind_base = VFS_DISK_DIRECT_BLOCKS + ptrs_per_blk;
            uint32_t *dind_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
            uint32_t *sub_buf = (uint32_t *)kmalloc(VFS_DISK_BLOCK_SIZE);
            if (virtio_blk_read_block(di->double_indirect, dind_buf) == 0) {
                bool dind_mod = false;
                uint32_t start_outer = (keep_blocks > dind_base)
                                           ? ((keep_blocks - dind_base) / ptrs_per_blk)
                                           : 0;
                uint32_t first_inner = (keep_blocks > dind_base)
                                           ? ((keep_blocks - dind_base) % ptrs_per_blk)
                                           : 0;
                for (uint32_t i = start_outer; i < ptrs_per_blk; i++) {
                    if (!dind_buf[i]) {
                        continue;
                    }
                    uint32_t inner_from = (i == start_outer) ? first_inner : 0;
                    if (virtio_blk_read_block(dind_buf[i], sub_buf) == 0) {
                        bool sub_mod = false;
                        for (uint32_t j = inner_from; j < ptrs_per_blk; j++) {
                            if (sub_buf[j]) {
                                free_disk_block(sub_buf[j]);
                                sub_buf[j] = 0;
                                sub_mod = true;
                            }
                        }
                        if (inner_from == 0) {
                            free_disk_block(dind_buf[i]);
                            dind_buf[i] = 0;
                            dind_mod = true;
                        } else if (sub_mod) {
                            virtio_blk_write_block(dind_buf[i], sub_buf);
                        }
                    }
                }
                if (keep_blocks <= dind_base) {
                    free_disk_block(di->double_indirect);
                    di->double_indirect = 0;
                } else if (dind_mod) {
                    virtio_blk_write_block(di->double_indirect, dind_buf);
                }
            }
            kfree(sub_buf);
            kfree(dind_buf);
        }
    }

    di->size = (uint32_t)new_size;
    vn->size = new_size;
    flush_inode(ino);
    return 0;
}

static bool disk_dir_is_empty(struct vnode *dir)
{
    uint32_t dir_ino = (uint32_t)(uintptr_t)dir->priv;
    struct vfs_disk_inode *di = &inode_table[dir_ino];
    size_t count = di->size / sizeof(struct vfs_disk_dirent);

    struct vfs_disk_dirent de;
    for (size_t i = 0; i < count; i++) {
        if (disk_file_read(dir, i * sizeof(de), &de, sizeof(de), 0) != (ssize_t)sizeof(de)) {
            break;
        }
        if (de.ino != 0) {
            return false;
        }
    }
    return true;
}

static int disk_dir_add_entry(struct vnode *dir, uint32_t child_ino, const char *name)
{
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
    size_t count = inode_table[dir_ino].size / sizeof(struct vfs_disk_dirent);
    struct vfs_disk_dirent existing;
    size_t target_off = inode_table[dir_ino].size;

    for (size_t i = 0; i < count; i++) {
        if (disk_file_read(dir, i * sizeof(existing), &existing, sizeof(existing), 0) !=
            (ssize_t)sizeof(existing)) {
            break;
        }
        if (existing.ino == 0) {
            target_off = i * sizeof(existing);
            break;
        }
    }

    if (disk_file_write(dir, target_off, &de, sizeof(de), 0) != (ssize_t)sizeof(de)) {
        return -ENOSPC;
    }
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
        if (disk_file_read(dir, i * sizeof(de), &de, sizeof(de), 0) != (ssize_t)sizeof(de)) {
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

    if (disk_dir_add_entry(dir, child_ino, name) != 0) {
        free_disk_inode(child_ino);
        return NULL;
    }
    return get_disk_vnode(child_ino);
}

static int disk_dir_unlink(struct vnode *dir, const char *name, bool is_dir)
{
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return -EINVAL;
    }
    uint32_t dir_ino = (uint32_t)(uintptr_t)dir->priv;
    struct vfs_disk_inode *di = &inode_table[dir_ino];
    size_t count = di->size / sizeof(struct vfs_disk_dirent);

    struct vfs_disk_dirent de;
    for (size_t i = 0; i < count; i++) {
        if (disk_file_read(dir, i * sizeof(de), &de, sizeof(de), 0) != (ssize_t)sizeof(de)) {
            break;
        }
        if (de.ino == 0 || strcmp(de.name, name) != 0) {
            continue;
        }

        uint32_t target_ino = de.ino;
        if (target_ino == VFS_DISK_ROOT_INO || target_ino >= sb.inode_count) {
            return -EBUSY;
        }

        uint16_t ttype = inode_table[target_ino].type;
        if (is_dir) {
            if (ttype != VFS_DISK_TYPE_DIR) {
                return -ENOTDIR;
            }
            struct vnode *target_vn = get_disk_vnode(target_ino);
            if (!target_vn || !disk_dir_is_empty(target_vn)) {
                return -ENOTEMPTY;
            }
        } else {
            if (ttype == VFS_DISK_TYPE_DIR) {
                return -EISDIR;
            }
        }

        struct vfs_disk_dirent empty;
        memset(&empty, 0, sizeof(empty));
        if (disk_file_write(dir, i * sizeof(empty), &empty, sizeof(empty), 0) != (ssize_t)sizeof(empty)) {
            return -EIO;
        }

        free_disk_inode(target_ino);
        return 0;
    }
    return -ENOENT;
}

static int disk_dir_rename(struct vnode *old_dir, const char *old_name,
                           struct vnode *new_dir, const char *new_name)
{
    if (new_dir->ops != &vfs_disk_dir_ops) {
        return -EXDEV;
    }
    if (strcmp(old_name, ".") == 0 || strcmp(old_name, "..") == 0 ||
        strcmp(new_name, ".") == 0 || strcmp(new_name, "..") == 0) {
        return -EINVAL;
    }
    if (old_dir == new_dir && strcmp(old_name, new_name) == 0) {
        return 0;
    }

    uint32_t old_dir_ino = (uint32_t)(uintptr_t)old_dir->priv;
    size_t old_count = inode_table[old_dir_ino].size / sizeof(struct vfs_disk_dirent);
    struct vfs_disk_dirent de;
    size_t old_slot = 0;
    uint32_t src_ino = 0;

    for (size_t i = 0; i < old_count; i++) {
        if (disk_file_read(old_dir, i * sizeof(de), &de, sizeof(de), 0) != (ssize_t)sizeof(de)) {
            break;
        }
        if (de.ino != 0 && strcmp(de.name, old_name) == 0) {
            old_slot = i;
            src_ino = de.ino;
            break;
        }
    }
    if (src_ino == 0) {
        return -ENOENT;
    }
    if (src_ino == VFS_DISK_ROOT_INO) {
        return -EBUSY;
    }

    uint32_t new_dir_ino = (uint32_t)(uintptr_t)new_dir->priv;
    size_t new_count = inode_table[new_dir_ino].size / sizeof(struct vfs_disk_dirent);
    bool dst_found = false;
    size_t dst_slot = 0;
    uint32_t dst_ino = 0;

    for (size_t i = 0; i < new_count; i++) {
        if (disk_file_read(new_dir, i * sizeof(de), &de, sizeof(de), 0) != (ssize_t)sizeof(de)) {
            break;
        }
        if (de.ino != 0 && strcmp(de.name, new_name) == 0) {
            dst_found = true;
            dst_slot = i;
            dst_ino = de.ino;
            break;
        }
    }

    if (dst_found) {
        if (dst_ino == src_ino) {
            return 0;
        }
        uint16_t src_type = inode_table[src_ino].type;
        uint16_t dst_type = inode_table[dst_ino].type;
        if (src_type == VFS_DISK_TYPE_DIR && dst_type != VFS_DISK_TYPE_DIR) {
            return -ENOTDIR;
        }
        if (src_type != VFS_DISK_TYPE_DIR && dst_type == VFS_DISK_TYPE_DIR) {
            return -EISDIR;
        }
        if (dst_type == VFS_DISK_TYPE_DIR) {
            struct vnode *dst_vn = get_disk_vnode(dst_ino);
            if (!dst_vn || !disk_dir_is_empty(dst_vn)) {
                return -ENOTEMPTY;
            }
        }

        struct vfs_disk_dirent repl;
        memset(&repl, 0, sizeof(repl));
        repl.ino = src_ino;
        size_t nlen = disk_strlen(new_name);
        if (nlen >= VFS_DISK_NAME_MAX) {
            nlen = VFS_DISK_NAME_MAX - 1;
        }
        memcpy(repl.name, new_name, nlen);
        repl.name[nlen] = '\0';
        if (disk_file_write(new_dir, dst_slot * sizeof(repl), &repl, sizeof(repl), 0) !=
            (ssize_t)sizeof(repl)) {
            return -EIO;
        }
        free_disk_inode(dst_ino);
    } else {
        int add_err = disk_dir_add_entry(new_dir, src_ino, new_name);
        if (add_err != 0) {
            return add_err;
        }
    }

    struct vfs_disk_dirent empty;
    memset(&empty, 0, sizeof(empty));
    if (disk_file_write(old_dir, old_slot * sizeof(empty), &empty, sizeof(empty), 0) !=
        (ssize_t)sizeof(empty)) {
        return -EIO;
    }
    return 0;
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
        if (disk_file_read(dir, idx * sizeof(de), &de, sizeof(de), 0) != (ssize_t)sizeof(de)) {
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
    .release = disk_vnode_release,
};

static const struct vnode_ops vfs_disk_dir_ops = {
    .lookup = disk_dir_lookup,
    .create = disk_dir_create,
    .unlink = disk_dir_unlink,
    .rename = disk_dir_rename,
    .getdents64 = disk_dir_getdents64,
    .release = disk_vnode_release,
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

    if (sb.magic != VFS_DISK_MAGIC ||
        (sb.version != 1U && sb.version != VFS_DISK_VERSION) ||
        sb.block_size != VFS_DISK_BLOCK_SIZE ||
        sb.inode_count == 0 || sb.inode_count > VFS_DISK_MAX_INODES) {
        printf("[DISK] invalid vFS superblock (magic=%x version=%u inodes=%u)\n",
               sb.magic, sb.version, sb.inode_count);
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
