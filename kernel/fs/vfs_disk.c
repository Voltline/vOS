// FILE: kernel/fs/vfs_disk.c
// Persistent vFS v3 file system over VirtIO-blk, with a write-through block cache

#include "vfs_disk.h"
#include "kernel.h"
#include "mm.h"
#include "syscall.h"
#include "vfs.h"
#include "virtio.h"

#define BLOCK_SIZE     VFS_DISK_BLOCK_SIZE
#define PTRS_PER_BLOCK (BLOCK_SIZE / sizeof(uint32_t))
#define DIND_BASE      (VFS_DISK_DIRECT_BLOCKS + PTRS_PER_BLOCK)
#define MAX_FILE_SIZE  ((DIND_BASE + (uint64_t)PTRS_PER_BLOCK * PTRS_PER_BLOCK) * BLOCK_SIZE)
#define INODES_PER_BLOCK (BLOCK_SIZE / sizeof(struct vfs_disk_inode))

_Static_assert(sizeof(struct vfs_disk_inode) == 128, "on-disk inode size");

static struct vfs_superblock sb;
static uint8_t *bitmap;                     // Whole allocation bitmap
static struct vfs_disk_inode *inode_table;  // Whole inode table
static struct vnode **vnode_table;          // In-memory vnode per inode
static uint32_t free_blocks;
static uint32_t alloc_hint;

static const struct vnode_ops disk_file_ops;
static const struct vnode_ops disk_dir_ops;
static const struct vnode_ops disk_symlink_ops;

// ===== Block cache =====

#define CACHE_SETS 256U
#define CACHE_WAYS 4U

struct cache_entry {
    uint32_t block; // 0 = empty (block 0 is never cached)
    uint32_t last_used;
    uint8_t *data;
};
static struct cache_entry cache[CACHE_SETS][CACHE_WAYS];
static uint32_t cache_clock;

// Return the cached contents of `block`, valid until the next cache_get(). If `load` is false
// the caller will overwrite the whole block. Returns NULL on an I/O error.
static uint8_t *cache_get(uint32_t block, bool load)
{
    struct cache_entry *set = cache[block % CACHE_SETS];
    struct cache_entry *victim = &set[0];
    for (uint32_t i = 0; i < CACHE_WAYS; i++) {
        if (set[i].block == block) {
            set[i].last_used = ++cache_clock;
            return set[i].data;
        }
        if (set[i].last_used < victim->last_used) {
            victim = &set[i];
        }
    }
    if (!victim->data) {
        victim->data = (uint8_t *)(uintptr_t)alloc_page();
    }
    victim->block = 0;
    if (load && virtio_blk_read_block(block, victim->data) != 0) {
        return NULL;
    }
    victim->block = block;
    victim->last_used = ++cache_clock;
    return victim->data;
}

static bool write_block(uint32_t block, const void *data)
{
    uint8_t *cached = cache_get(block, false);
    if (cached != data) {
        memcpy(cached, data, BLOCK_SIZE);
    }
    return virtio_blk_write_block(block, cached) == 0;
}

// ===== Allocation =====

static void flush_bitmap(uint32_t block)
{
    uint32_t idx = block / (BLOCK_SIZE * 8);
    virtio_blk_write_block(sb.bitmap_start + idx, bitmap + (size_t)idx * BLOCK_SIZE);
}

static void flush_inode(uint32_t ino)
{
    uint32_t idx = ino / INODES_PER_BLOCK;
    virtio_blk_write_block(sb.inode_start + idx, &inode_table[idx * INODES_PER_BLOCK]);
}

// Allocate a block for `di` without initializing it on disk. Returns 0 if the disk is full.
static uint32_t alloc_block(struct vfs_disk_inode *di)
{
    uint32_t span = sb.total_blocks - sb.data_start;
    for (uint32_t i = 0; i < span; i++) {
        uint32_t b = sb.data_start + (alloc_hint + i) % span;
        if (!(bitmap[b / 8] & (1U << (b % 8)))) {
            bitmap[b / 8] |= (uint8_t)(1U << (b % 8));
            alloc_hint = b - sb.data_start + 1;
            free_blocks--;
            di->blocks++;
            flush_bitmap(b);
            return b;
        }
    }
    return 0;
}

static void free_block(struct vfs_disk_inode *di, uint32_t b)
{
    if (b >= sb.data_start && b < sb.total_blocks) {
        bitmap[b / 8] &= (uint8_t)~(1U << (b % 8));
        free_blocks++;
        di->blocks--;
    }
}

// Read pointer `idx` of the pointer block `*table`. With `create`, allocate the table and the
// target as needed; `*fresh` is then set if the target block has no valid contents yet.
static uint32_t table_entry(struct vfs_disk_inode *di, uint32_t *table, uint32_t idx, bool create,
                            bool *fresh)
{
    if (*table == 0) {
        if (!create || (*table = alloc_block(di)) == 0) {
            return 0;
        }
        uint8_t *t = cache_get(*table, false);
        memset(t, 0, BLOCK_SIZE);
        write_block(*table, t);
    }
    uint32_t *ptrs = (uint32_t *)(void *)cache_get(*table, true);
    if (!ptrs) {
        return 0;
    }
    uint32_t block = ptrs[idx];
    if (block == 0 && create && (block = alloc_block(di)) != 0) {
        ptrs[idx] = block;
        write_block(*table, ptrs);
        *fresh = true;
    }
    return block;
}

// Map a file block to a disk block (0 for a hole, or if allocation failed).
static uint32_t map_block(struct vfs_disk_inode *di, uint64_t lbn, bool create, bool *fresh)
{
    if (lbn < VFS_DISK_DIRECT_BLOCKS) {
        if (di->direct[lbn] == 0 && create && (di->direct[lbn] = alloc_block(di)) != 0) {
            *fresh = true;
        }
        return di->direct[lbn];
    }
    if (lbn < DIND_BASE) {
        uint32_t table = di->indirect;
        uint32_t block = table_entry(di, &table, (uint32_t)(lbn - VFS_DISK_DIRECT_BLOCKS), create, fresh);
        di->indirect = table;
        return block;
    }
    lbn -= DIND_BASE;
    uint32_t outer = di->double_indirect;
    bool new_inner = false;
    uint32_t inner = table_entry(di, &outer, (uint32_t)(lbn / PTRS_PER_BLOCK), create, &new_inner);
    di->double_indirect = outer;
    if (inner == 0) {
        return 0;
    }
    if (new_inner) {
        uint8_t *t = cache_get(inner, false);
        memset(t, 0, BLOCK_SIZE);
        write_block(inner, t);
    }
    return table_entry(di, &inner, (uint32_t)(lbn % PTRS_PER_BLOCK), create, fresh);
}

// Free the entries of pointer block `table` from index `from` on, then the table itself if that
// leaves it empty. `depth` is 1 for an indirect block, 2 for a double-indirect one.
static uint32_t free_table(struct vfs_disk_inode *di, uint32_t table, uint64_t from, int depth)
{
    uint64_t span = depth == 1 ? 1 : PTRS_PER_BLOCK;
    if (table == 0 || from >= span * PTRS_PER_BLOCK) {
        return table;
    }
    uint8_t *copy = (uint8_t *)kmalloc(BLOCK_SIZE); // Recursion reuses the cache
    uint8_t *cached = cache_get(table, true);
    if (!cached) {
        kfree(copy);
        return table;
    }
    memcpy(copy, cached, BLOCK_SIZE);
    uint32_t *ptrs = (uint32_t *)(void *)copy;
    for (uint64_t i = from / span; i < PTRS_PER_BLOCK; i++) {
        if (ptrs[i] == 0) {
            continue;
        }
        if (depth == 2) {
            uint64_t start = i * span;
            ptrs[i] = free_table(di, ptrs[i], from > start ? from - start : 0, 1);
        } else {
            free_block(di, ptrs[i]);
            ptrs[i] = 0;
        }
    }
    if (from == 0) {
        free_block(di, table);
        table = 0;
    } else {
        write_block(table, copy);
    }
    kfree(copy);
    return table;
}

static void free_blocks_from(struct vfs_disk_inode *di, uint64_t keep)
{
    for (uint64_t i = keep; i < VFS_DISK_DIRECT_BLOCKS; i++) {
        if (di->direct[i]) {
            free_block(di, di->direct[i]);
            di->direct[i] = 0;
        }
    }
    di->indirect = free_table(di, di->indirect,
                              keep > VFS_DISK_DIRECT_BLOCKS ? keep - VFS_DISK_DIRECT_BLOCKS : 0, 1);
    di->double_indirect = free_table(di, di->double_indirect, keep > DIND_BASE ? keep - DIND_BASE : 0, 2);
    for (uint32_t i = 0; i < sb.bitmap_blocks; i++) {
        flush_bitmap(i * BLOCK_SIZE * 8);
    }
}

// ===== Inodes =====

static struct vfs_disk_inode *inode_of(const struct vnode *vn)
{
    return &inode_table[vn->ino];
}

static void disk_sync(struct vnode *vn)
{
    struct vfs_disk_inode *di = inode_of(vn);
    di->mode = (uint16_t)vn->mode;
    di->nlink = (uint16_t)vn->nlink;
    di->uid = vn->uid;
    di->gid = vn->gid;
    di->size = vn->size;
    di->atime = vn->atime;
    di->mtime = vn->mtime;
    di->ctime = vn->ctime;
    di->reserved[0] = (uint32_t)vn->rdev; // Device nodes: the device number
    flush_inode((uint32_t)vn->ino);
}

static struct vnode *get_vnode(uint32_t ino)
{
    if (ino == 0 || ino >= sb.inode_count || inode_table[ino].mode == 0) {
        return NULL;
    }
    if (vnode_table[ino]) {
        return vnode_table[ino];
    }
    const struct vfs_disk_inode *di = &inode_table[ino];
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    vnode_init(vn, di->mode);
    vn->dev = DEV_DISK;
    vn->ino = ino;
    vn->nlink = di->nlink;
    vn->uid = di->uid;
    vn->gid = di->gid;
    vn->size = di->size;
    vn->atime = di->atime;
    vn->mtime = di->mtime;
    vn->ctime = di->ctime;
    vn->rdev = vn->type == VNODE_CHARDEV ? di->reserved[0] : 0;
    if (vn->type == VNODE_DIR) {
        vn->ops = &disk_dir_ops;
    } else if (vn->type == VNODE_SYMLINK) {
        vn->ops = &disk_symlink_ops;
    } else {
        vn->ops = &disk_file_ops;
    }
    vnode_table[ino] = vn;
    return vn;
}

static struct vnode *disk_alloc(struct vnode *dir, uint32_t mode)
{
    (void)dir;
    for (uint32_t ino = VFS_DISK_ROOT_INO + 1; ino < sb.inode_count; ino++) {
        if (inode_table[ino].mode == 0) {
            memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
            inode_table[ino].mode = (uint16_t)mode;
            struct vnode *vn = get_vnode(ino);
            vn->atime = vn->mtime = vn->ctime = realtime_ns();
            return vn;
        }
    }
    return NULL;
}

// The last reference to a deleted inode is gone: reclaim its storage.
static void disk_release(struct vnode *vn)
{
    uint32_t ino = (uint32_t)vn->ino;
    free_blocks_from(&inode_table[ino], 0);
    memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
    flush_inode(ino);
    vnode_table[ino] = NULL;
    kfree(vn);
}

static void disk_statfs(struct vnode *vn, struct linux_statfs *st)
{
    (void)vn;
    st->f_type = VFS_DISK_MAGIC;
    st->f_blocks = sb.total_blocks - sb.data_start;
    st->f_bfree = st->f_bavail = free_blocks;
    st->f_files = sb.inode_count - 1;
    for (uint32_t ino = 1; ino < sb.inode_count; ino++) {
        st->f_ffree += inode_table[ino].mode == 0;
    }
}

// ===== File data =====

static ssize_t disk_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
    if (offset >= vn->size) {
        return 0;
    }
    if (len > vn->size - offset) {
        len = vn->size - offset;
    }
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        size_t off = (offset + done) % BLOCK_SIZE;
        size_t chunk = BLOCK_SIZE - off < len - done ? BLOCK_SIZE - off : len - done;
        uint32_t block = map_block(inode_of(vn), (offset + done) / BLOCK_SIZE, false, NULL);
        const uint8_t *src = block ? cache_get(block, true) : NULL;
        if (src) {
            memcpy(dst + done, src + off, chunk);
        } else if (block == 0) {
            memset(dst + done, 0, chunk);
        } else {
            return done > 0 ? (ssize_t)done : -EIO;
        }
        done += chunk;
    }
    return (ssize_t)done;
}

// The caller syncs the inode, whose block pointers may have changed.
static ssize_t disk_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)flags;
    if (offset >= MAX_FILE_SIZE || len > MAX_FILE_SIZE - offset) {
        return -EFBIG;
    }
    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0;
    ssize_t err = 0;
    while (done < len) {
        size_t off = (offset + done) % BLOCK_SIZE;
        size_t chunk = BLOCK_SIZE - off < len - done ? BLOCK_SIZE - off : len - done;
        bool fresh = false;
        uint32_t block = map_block(inode_of(vn), (offset + done) / BLOCK_SIZE, true, &fresh);
        if (block == 0) {
            err = -ENOSPC;
            break;
        }
        uint8_t *data = cache_get(block, !fresh && chunk != BLOCK_SIZE);
        if (!data) {
            err = -EIO;
            break;
        }
        if (fresh) {
            memset(data, 0, BLOCK_SIZE);
        }
        memcpy(data + off, src + done, chunk);
        if (!write_block(block, data)) {
            err = -EIO;
            break;
        }
        done += chunk;
    }
    if (offset + done > vn->size) {
        vn->size = offset + done;
    }
    return done > 0 ? (ssize_t)done : err;
}

static int disk_truncate(struct vnode *vn, size_t new_size)
{
    if (new_size > MAX_FILE_SIZE) {
        return -EFBIG;
    }
    if (new_size < vn->size) {
        // Clear the tail of the last kept block so that growing again reads zeros.
        size_t off = new_size % BLOCK_SIZE;
        uint32_t block = off ? map_block(inode_of(vn), new_size / BLOCK_SIZE, false, NULL) : 0;
        uint8_t *data = block ? cache_get(block, true) : NULL;
        if (data) {
            memset(data + off, 0, BLOCK_SIZE - off);
            write_block(block, data);
        }
        free_blocks_from(inode_of(vn), (new_size + BLOCK_SIZE - 1) / BLOCK_SIZE);
    }
    vn->size = new_size;
    return 0;
}

// ===== Directories =====

static size_t name_length(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static bool name_equals(const struct vfs_disk_dirent *de, const char *name, size_t len)
{
    if (de->ino == 0 || de->name_len != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (de->name[i] != name[i]) {
            return false;
        }
    }
    return true;
}

// Cached contents of a directory block; its disk block number is returned in `*out_block`.
static uint8_t *dir_block(struct vnode *dir, size_t pos, uint32_t *out_block)
{
    *out_block = map_block(inode_of(dir), pos / BLOCK_SIZE, false, NULL);
    return *out_block ? cache_get(*out_block, true) : NULL;
}

static struct vfs_disk_dirent *entry_at(uint8_t *data, size_t off)
{
    struct vfs_disk_dirent *de = (struct vfs_disk_dirent *)(void *)(data + off);
    // Stop at corrupted records rather than looping or running past the block.
    return de->rec_len >= sizeof(*de) && off + de->rec_len <= BLOCK_SIZE ? de : NULL;
}

// Find `name`. `*prev` receives the preceding record in the same block, if any.
static struct vfs_disk_dirent *dir_find(struct vnode *dir, const char *name, uint32_t *block,
                                        uint8_t **data, struct vfs_disk_dirent **prev)
{
    size_t len = name_length(name);
    for (size_t base = 0; base < dir->size; base += BLOCK_SIZE) {
        *data = dir_block(dir, base, block);
        *prev = NULL;
        struct vfs_disk_dirent *de;
        for (size_t off = 0; *data && off < BLOCK_SIZE && (de = entry_at(*data, off)); off += de->rec_len) {
            if (name_equals(de, name, len)) {
                return de;
            }
            *prev = de;
        }
    }
    return NULL;
}

static struct vnode *disk_lookup(struct vnode *dir, const char *name)
{
    uint32_t block;
    uint8_t *data;
    struct vfs_disk_dirent *prev;
    struct vfs_disk_dirent *de = dir_find(dir, name, &block, &data, &prev);
    return de ? get_vnode(de->ino) : NULL;
}

static void fill_entry(struct vfs_disk_dirent *de, uint32_t ino, const char *name, size_t len)
{
    de->ino = ino;
    de->name_len = (uint8_t)len;
    de->reserved = 0;
    memcpy(de->name, name, len);
}

static int disk_add(struct vnode *dir, const char *name, struct vnode *vn)
{
    size_t len = name_length(name);
    size_t need = VFS_DISK_DIRENT_SIZE(len);
    for (size_t base = 0; base < dir->size; base += BLOCK_SIZE) {
        uint32_t block;
        uint8_t *data = dir_block(dir, base, &block);
        struct vfs_disk_dirent *de;
        for (size_t off = 0; data && off < BLOCK_SIZE && (de = entry_at(data, off)); off += de->rec_len) {
            size_t used = de->ino ? VFS_DISK_DIRENT_SIZE(de->name_len) : 0;
            if (de->rec_len < used + need) {
                continue;
            }
            if (used > 0) { // Split off the slack behind this entry
                struct vfs_disk_dirent *tail = (struct vfs_disk_dirent *)(void *)(data + off + used);
                tail->rec_len = (uint16_t)(de->rec_len - used);
                de->rec_len = (uint16_t)used;
                de = tail;
            }
            fill_entry(de, (uint32_t)vn->ino, name, len);
            return write_block(block, data) ? 0 : -EIO;
        }
    }

    uint8_t *data = (uint8_t *)kzalloc(BLOCK_SIZE);
    struct vfs_disk_dirent *de = (struct vfs_disk_dirent *)(void *)data;
    de->rec_len = BLOCK_SIZE;
    fill_entry(de, (uint32_t)vn->ino, name, len);
    ssize_t n = disk_write(dir, dir->size, data, BLOCK_SIZE, 0);
    kfree(data);
    return n == (ssize_t)BLOCK_SIZE ? 0 : n < 0 ? (int)n : -ENOSPC;
}

static int disk_remove(struct vnode *dir, const char *name)
{
    uint32_t block;
    uint8_t *data;
    struct vfs_disk_dirent *prev;
    struct vfs_disk_dirent *de = dir_find(dir, name, &block, &data, &prev);
    if (!de) {
        return -ENOENT;
    }
    if (prev) {
        prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
    } else {
        de->ino = 0;
    }
    return write_block(block, data) ? 0 : -EIO;
}

static int disk_replace(struct vnode *dir, const char *name, struct vnode *vn)
{
    uint32_t block;
    uint8_t *data;
    struct vfs_disk_dirent *prev;
    struct vfs_disk_dirent *de = dir_find(dir, name, &block, &data, &prev);
    if (!de) {
        return -ENOENT;
    }
    de->ino = (uint32_t)vn->ino;
    return write_block(block, data) ? 0 : -EIO;
}

// Call `visit` for each entry at or after byte position `start` until it returns true.
static bool dir_iterate(struct vnode *dir, size_t start,
                        bool (*visit)(const struct vfs_disk_dirent *de, size_t next, void *arg), void *arg)
{
    for (size_t base = start - start % BLOCK_SIZE; base < dir->size; base += BLOCK_SIZE) {
        uint32_t block;
        uint8_t *data = dir_block(dir, base, &block);
        struct vfs_disk_dirent *de;
        // Records may have been merged since `start` was issued, so walk from the block start.
        for (size_t off = 0; data && off < BLOCK_SIZE && (de = entry_at(data, off)); off += de->rec_len) {
            if (base + off >= start && de->ino != 0 && visit(de, base + off + de->rec_len, arg)) {
                return true;
            }
        }
    }
    return false;
}

static bool visit_any(const struct vfs_disk_dirent *de, size_t next, void *arg)
{
    (void)de;
    (void)next;
    (void)arg;
    return true;
}

static bool disk_is_empty(struct vnode *dir)
{
    return !dir_iterate(dir, 0, visit_any, NULL);
}

struct name_query {
    uint64_t ino;
    char *name;
};

static bool visit_name(const struct vfs_disk_dirent *de, size_t next, void *arg)
{
    (void)next;
    struct name_query *q = (struct name_query *)arg;
    if (de->ino != q->ino) {
        return false;
    }
    memcpy(q->name, de->name, de->name_len);
    q->name[de->name_len] = '\0';
    return true;
}

static bool disk_name_of(struct vnode *dir, const struct vnode *child, char name[VFS_NAME_MAX + 1])
{
    struct name_query q = {.ino = child->ino, .name = name};
    return child->dev == dir->dev && dir_iterate(dir, 0, visit_name, &q);
}

struct dents_query {
    void *buf;
    size_t len;
    size_t used;
    size_t *offset;
};

static bool visit_dents(const struct vfs_disk_dirent *de, size_t next, void *arg)
{
    struct dents_query *q = (struct dents_query *)arg;
    if (!vfs_emit_dirent(q->buf, q->len, &q->used, de->ino, (int64_t)next, inode_table[de->ino].mode,
                         de->name, de->name_len)) {
        return true;
    }
    *q->offset = next;
    return false;
}

static ssize_t disk_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    struct dents_query q = {.buf = buf, .len = len, .offset = offset};
    bool full = dir_iterate(dir, *offset, visit_dents, &q);
    return full && q.used == 0 ? -EINVAL : (ssize_t)q.used;
}

static const struct vnode_ops disk_file_ops = {
    .read = disk_read,
    .write = disk_write,
    .truncate = disk_truncate,
    .sync = disk_sync,
    .statfs = disk_statfs,
    .release = disk_release,
};

static const struct vnode_ops disk_symlink_ops = {
    .read = disk_read,
    .write = disk_write,
    .sync = disk_sync,
    .statfs = disk_statfs,
    .release = disk_release,
};

static const struct vnode_ops disk_dir_ops = {
    .lookup = disk_lookup,
    .alloc = disk_alloc,
    .add = disk_add,
    .remove = disk_remove,
    .replace = disk_replace,
    .is_empty = disk_is_empty,
    .name_of = disk_name_of,
    .getdents64 = disk_getdents64,
    .sync = disk_sync,
    .statfs = disk_statfs,
    .release = disk_release,
};

// ===== Mounting =====

static uint8_t *read_blocks(uint32_t start, uint32_t count)
{
    uint8_t *mem = (uint8_t *)(uintptr_t)alloc_pages(count);
    for (uint32_t i = 0; i < count; i++) {
        if (virtio_blk_read_block(start + i, mem + (size_t)i * BLOCK_SIZE) != 0) {
            return NULL;
        }
    }
    return mem;
}

struct vnode *vfs_disk_mount(void)
{
    uint8_t *blk0 = (uint8_t *)kmalloc(BLOCK_SIZE);
    bool ok = virtio_blk_read_block(0, blk0) == 0;
    memcpy(&sb, blk0, sizeof(sb));
    kfree(blk0);

    uint64_t disk_blocks = virtio_blk_capacity_sectors() / (BLOCK_SIZE / VIRTIO_BLK_SECTOR_SIZE);
    if (!ok || sb.magic != VFS_DISK_MAGIC || sb.version != VFS_DISK_VERSION ||
        sb.block_size != BLOCK_SIZE || sb.total_blocks > disk_blocks ||
        sb.inode_count <= VFS_DISK_ROOT_INO || sb.data_start >= sb.total_blocks ||
        (uint64_t)sb.bitmap_blocks * BLOCK_SIZE * 8 < sb.total_blocks ||
        (uint64_t)sb.inode_blocks * INODES_PER_BLOCK < sb.inode_count) {
        printf("[DISK] not a vFS v3 image (magic=%x version=%u); rebuild it with `make disk`\n",
               sb.magic, sb.version);
        return NULL;
    }

    bitmap = read_blocks(sb.bitmap_start, sb.bitmap_blocks);
    inode_table = (struct vfs_disk_inode *)(void *)read_blocks(sb.inode_start, sb.inode_blocks);
    if (!bitmap || !inode_table) {
        return NULL;
    }
    size_t table_bytes = align_up(sb.inode_count * sizeof(struct vnode *), PAGE_SIZE);
    vnode_table = (struct vnode **)(uintptr_t)alloc_pages(table_bytes / PAGE_SIZE);

    for (uint32_t b = sb.data_start; b < sb.total_blocks; b++) {
        free_blocks += !(bitmap[b / 8] & (1U << (b % 8)));
    }
    // Reclaim files that were deleted while still open when the system last stopped.
    for (uint32_t ino = VFS_DISK_ROOT_INO + 1; ino < sb.inode_count; ino++) {
        if (inode_table[ino].mode != 0 && inode_table[ino].nlink == 0) {
            free_blocks_from(&inode_table[ino], 0);
            memset(&inode_table[ino], 0, sizeof(struct vfs_disk_inode));
            flush_inode(ino);
        }
    }
    return get_vnode(VFS_DISK_ROOT_INO);
}
