// FILE: kernel/vfs.c
// Abstract VFS core with in-memory tmpfs and /dev character devices

#include "tty.h"
#include "vfs.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "syscall.h"
#include "trap.h"

#define VFS_MAX_NAME 64

#define VFS_MAX_NAME 64

// QEMU virt NS16550A UART0 MMIO registers
#define UART0_BASE   0x10000000UL
#define UART0_RBR    ((volatile uint8_t *)(UART0_BASE + 0))
#define UART0_LSR    ((volatile uint8_t *)(UART0_BASE + 5))
#define UART_LSR_DR  0x01U

struct tmpfs_entry {
    char name[VFS_MAX_NAME];
    struct vnode *vnode;
    struct tmpfs_entry *next;
};

struct tmpfs_node {
    // For VNODE_DIR
    struct tmpfs_entry *children;
    // For VNODE_FILE
    uint8_t *data;
    size_t capacity;
    bool readonly;
};

static struct vnode *root_vnode = NULL;
static uint64_t next_ino = 1;

static size_t str_len(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void str_ncpy(char *dst, const char *src, size_t max_len)
{
    size_t i = 0;
    while (i + 1 < max_len && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

// Serializes all tmpfs and vFS operations. Pipes, sockets, and devices have their own locks.
static struct mutex fs_mutex = MUTEX_INIT("fs");

static bool is_fs_vnode(const struct vnode *vn)
{
    return vn->type == VNODE_FILE || vn->type == VNODE_DIR;
}

// ===== Character Devices =====

static ssize_t null_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
    (void)vn;
    (void)offset;
    (void)buf;
    (void)len;
    return 0;
}

static ssize_t null_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)flags;
    (void)vn;
    (void)offset;
    (void)buf;
    return (ssize_t)len;
}

static const struct vnode_ops null_ops = {
    .read = null_read,
    .write = null_write,
};

// ===== Anonymous Pipes =====

#define PIPE_BUF_SIZE 4096

struct pipe_buf {
    struct spinlock lock;
    uint8_t data[PIPE_BUF_SIZE];
    size_t read_pos;
    size_t write_pos;
    size_t count;
    bool read_closed;
    bool write_closed;
};

static ssize_t pipe_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    if (len == 0) {
        return 0;
    }
    struct pipe_buf *pb = (struct pipe_buf *)vn->priv;
    spin_lock(&pb->lock);
    while (pb->count == 0) {
        ssize_t ret = pb->write_closed ? 0
                    : (flags & O_NONBLOCK) ? -EAGAIN
                    : proc_sleep(pb, &pb->lock, 0, true) != 0 ? -ERESTARTSYS : 1;
        if (ret <= 0) {
            spin_unlock(&pb->lock);
            return ret;
        }
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t to_read = (len < pb->count) ? len : pb->count;
    for (size_t i = 0; i < to_read; i++) {
        dst[i] = pb->data[pb->read_pos];
        pb->read_pos = (pb->read_pos + 1) % PIPE_BUF_SIZE;
    }
    pb->count -= to_read;
    proc_wakeup_io(pb);
    spin_unlock(&pb->lock);
    return (ssize_t)to_read;
}

// Writes of up to PIPE_BUF_SIZE bytes are atomic.
static ssize_t pipe_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)offset;
    struct pipe_buf *pb = (struct pipe_buf *)vn->priv;
    const uint8_t *src = (const uint8_t *)buf;
    size_t need = (len <= PIPE_BUF_SIZE) ? len : 1;
    size_t written = 0;

    spin_lock(&pb->lock);
    while (written < len) {
        ssize_t err = 0;
        if (pb->read_closed) {
            err = -EPIPE;
        } else if (PIPE_BUF_SIZE - pb->count < need) {
            if (flags & O_NONBLOCK) {
                err = -EAGAIN;
            } else if (proc_sleep(pb, &pb->lock, 0, true) != 0) {
                err = -ERESTARTSYS;
            } else {
                continue;
            }
        }
        if (err != 0) {
            spin_unlock(&pb->lock);
            return written > 0 ? (ssize_t)written : err;
        }
        size_t space = PIPE_BUF_SIZE - pb->count;
        size_t chunk = (len - written < space) ? (len - written) : space;
        for (size_t i = 0; i < chunk; i++) {
            pb->data[pb->write_pos] = src[written + i];
            pb->write_pos = (pb->write_pos + 1) % PIPE_BUF_SIZE;
        }
        pb->count += chunk;
        written += chunk;
        proc_wakeup_io(pb);
    }
    spin_unlock(&pb->lock);
    return (ssize_t)written;
}

static void pipe_close_end(struct vnode *vn, bool write_end)
{
    struct pipe_buf *pb = (struct pipe_buf *)vn->priv;
    spin_lock(&pb->lock);
    if (write_end) {
        pb->write_closed = true;
    } else {
        pb->read_closed = true;
    }
    bool unused = pb->read_closed && pb->write_closed;
    proc_wakeup_io(pb);
    spin_unlock(&pb->lock);
    if (unused) {
        kfree(pb);
    }
    kfree(vn);
}

static void pipe_read_release(struct vnode *vn)
{
    pipe_close_end(vn, false);
}

static void pipe_write_release(struct vnode *vn)
{
    pipe_close_end(vn, true);
}

static const struct vnode_ops pipe_read_ops = {
    .read = pipe_read,
    .release = pipe_read_release,
};

static const struct vnode_ops pipe_write_ops = {
    .write = pipe_write,
    .release = pipe_write_release,
};

int vfs_pipe(struct file **out_r, struct file **out_w)
{
    if (!out_r || !out_w) {
        return -EINVAL;
    }
    struct pipe_buf *pb = (struct pipe_buf *)kzalloc(sizeof(struct pipe_buf));
    struct vnode *r_vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    struct vnode *w_vn = (struct vnode *)kzalloc(sizeof(struct vnode));

    r_vn->type = VNODE_PIPE;
    r_vn->ino = next_ino++;
    r_vn->mode = S_IFIFO | 0600;
    r_vn->ops = &pipe_read_ops;
    r_vn->priv = pb;
    r_vn->refcount = 1;

    w_vn->type = VNODE_PIPE;
    w_vn->ino = next_ino++;
    w_vn->mode = S_IFIFO | 0600;
    w_vn->ops = &pipe_write_ops;
    w_vn->priv = pb;
    w_vn->refcount = 1;

    struct file *rf = (struct file *)kzalloc(sizeof(struct file));
    rf->vnode = r_vn;
    rf->flags = O_RDONLY;
    rf->refcount = 1;

    struct file *wf = (struct file *)kzalloc(sizeof(struct file));
    wf->vnode = w_vn;
    wf->flags = O_WRONLY;
    wf->refcount = 1;

    *out_r = rf;
    *out_w = wf;
    return 0;
}

// ===== In-Memory tmpfs =====

static const struct vnode_ops tmpfs_file_ops;
static const struct vnode_ops tmpfs_dir_ops;

static struct vnode *tmpfs_alloc_vnode(enum vnode_type type)
{
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    struct tmpfs_node *tn = (struct tmpfs_node *)kzalloc(sizeof(struct tmpfs_node));
    vn->type = type;
    vn->ino = next_ino++;
    vn->priv = tn;
    vn->refcount = 1;
    if (type == VNODE_DIR) {
        vn->mode = S_IFDIR | 0755;
        vn->ops = &tmpfs_dir_ops;
    } else {
        vn->mode = S_IFREG | 0644;
        vn->ops = &tmpfs_file_ops;
    }
    return vn;
}

static ssize_t tmpfs_file_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
    struct tmpfs_node *tn = (struct tmpfs_node *)vn->priv;
    if (offset >= vn->size) {
        return 0;
    }
    size_t avail = vn->size - offset;
    size_t to_read = (len < avail) ? len : avail;
    if (to_read > 0 && tn->data) {
        memcpy(buf, tn->data + offset, to_read);
    }
    return (ssize_t)to_read;
}

static ssize_t tmpfs_file_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)flags;
    struct tmpfs_node *tn = (struct tmpfs_node *)vn->priv;
    if (tn->readonly) {
        return -EACCES;
    }
    if (len == 0) {
        return 0;
    }

    size_t needed = offset + len;
    if (needed > tn->capacity) {
        size_t new_cap = tn->capacity ? tn->capacity : 256;
        while (new_cap < needed) {
            new_cap *= 2;
        }
        uint8_t *new_data = (uint8_t *)kzalloc(new_cap);
        if (tn->data && vn->size > 0) {
            memcpy(new_data, tn->data, vn->size);
        }
        if (tn->data) {
            kfree(tn->data);
        }
        tn->data = new_data;
        tn->capacity = new_cap;
    }

    memcpy(tn->data + offset, buf, len);
    if (needed > vn->size) {
        vn->size = needed;
    }
    return (ssize_t)len;
}

static void tmpfs_vnode_release(struct vnode *vn)
{
    if (!vn) {
        return;
    }
    struct tmpfs_node *tn = (struct tmpfs_node *)vn->priv;
    if (tn) {
        if (vn->type == VNODE_FILE && tn->data && !tn->readonly) {
            kfree(tn->data);
        }
        kfree(tn);
    }
    kfree(vn);
}

static int tmpfs_file_truncate(struct vnode *vn, size_t new_size)
{
    struct tmpfs_node *tn = (struct tmpfs_node *)vn->priv;
    if (tn->readonly) {
        return -EACCES;
    }
    if (new_size > tn->capacity) {
        size_t new_cap = tn->capacity ? tn->capacity : 256;
        while (new_cap < new_size) {
            new_cap *= 2;
        }
        uint8_t *new_data = (uint8_t *)kzalloc(new_cap);
        if (tn->data && vn->size > 0) {
            memcpy(new_data, tn->data, vn->size);
        }
        if (tn->data) {
            kfree(tn->data);
        }
        tn->data = new_data;
        tn->capacity = new_cap;
    } else if (new_size > vn->size && tn->data) {
        memset(tn->data + vn->size, 0, new_size - vn->size);
    } else if (new_size < vn->size && tn->data) {
        memset(tn->data + new_size, 0, vn->size - new_size);
    }
    vn->size = new_size;
    return 0;
}

static struct vnode *tmpfs_dir_lookup(struct vnode *dir, const char *name)
{
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return dir;
    }
    struct tmpfs_node *tn = (struct tmpfs_node *)dir->priv;
    for (struct tmpfs_entry *e = tn->children; e; e = e->next) {
        if (strcmp(e->name, name) == 0) {
            return e->vnode;
        }
    }
    return NULL;
}

static struct vnode *tmpfs_dir_link(struct vnode *dir, const char *name, struct vnode *child)
{
    struct tmpfs_node *tn = (struct tmpfs_node *)dir->priv;
    struct tmpfs_entry *e = (struct tmpfs_entry *)kzalloc(sizeof(struct tmpfs_entry));
    str_ncpy(e->name, name, VFS_MAX_NAME);
    e->vnode = child;
    e->next = tn->children;
    tn->children = e;
    return child;
}

static struct vnode *tmpfs_dir_create(struct vnode *dir, const char *name, enum vnode_type type)
{
    struct vnode *child = tmpfs_alloc_vnode(type);
    return tmpfs_dir_link(dir, name, child);
}

static int tmpfs_dir_unlink(struct vnode *dir, const char *name, bool is_dir)
{
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return -EINVAL;
    }
    struct tmpfs_node *tn = (struct tmpfs_node *)dir->priv;
    struct tmpfs_entry **pp = &tn->children;
    while (*pp) {
        struct tmpfs_entry *e = *pp;
        if (strcmp(e->name, name) == 0) {
            struct vnode *vn = e->vnode;
            if (is_dir) {
                if (vn->type != VNODE_DIR) {
                    return -ENOTDIR;
                }
                if (vn->ops != &tmpfs_dir_ops) {
                    return -EBUSY;
                }
                struct tmpfs_node *ctn = (struct tmpfs_node *)vn->priv;
                if (ctn->children != NULL) {
                    return -ENOTEMPTY;
                }
            } else {
                if (vn->type == VNODE_DIR) {
                    return -EISDIR;
                }
                if (vn->type == VNODE_FILE) {
                    struct tmpfs_node *ftn = (struct tmpfs_node *)vn->priv;
                    if (ftn && ftn->readonly) {
                        return -EACCES;
                    }
                }
            }
            *pp = e->next;
            kfree(e);
            vn->refcount--;
            if (vn->refcount <= 0 && vn->ops && vn->ops->release) {
                vn->ops->release(vn);
            }
            return 0;
        }
        pp = &(*pp)->next;
    }
    return -ENOENT;
}

static int tmpfs_dir_rename(struct vnode *old_dir, const char *old_name,
                            struct vnode *new_dir, const char *new_name)
{
    if (new_dir->ops != &tmpfs_dir_ops) {
        return -EXDEV;
    }
    if (strcmp(old_name, ".") == 0 || strcmp(old_name, "..") == 0 ||
        strcmp(new_name, ".") == 0 || strcmp(new_name, "..") == 0) {
        return -EINVAL;
    }
    if (old_dir == new_dir && strcmp(old_name, new_name) == 0) {
        return 0;
    }

    struct tmpfs_node *old_tn = (struct tmpfs_node *)old_dir->priv;
    struct tmpfs_entry **old_pp = &old_tn->children;
    struct tmpfs_entry *old_e = NULL;
    while (*old_pp) {
        if (strcmp((*old_pp)->name, old_name) == 0) {
            old_e = *old_pp;
            break;
        }
        old_pp = &(*old_pp)->next;
    }
    if (!old_e) {
        return -ENOENT;
    }
    if (old_e->vnode->type == VNODE_DIR && old_e->vnode->ops != &tmpfs_dir_ops) {
        return -EBUSY;
    }

    struct tmpfs_node *new_tn = (struct tmpfs_node *)new_dir->priv;
    struct tmpfs_entry **new_pp = &new_tn->children;
    while (*new_pp) {
        struct tmpfs_entry *dst_e = *new_pp;
        if (strcmp(dst_e->name, new_name) == 0) {
            struct vnode *dst_vn = dst_e->vnode;
            if (old_e->vnode->type == VNODE_DIR && dst_vn->type != VNODE_DIR) {
                return -ENOTDIR;
            }
            if (old_e->vnode->type != VNODE_DIR && dst_vn->type == VNODE_DIR) {
                return -EISDIR;
            }
            if (dst_vn->type == VNODE_DIR) {
                if (dst_vn->ops != &tmpfs_dir_ops) {
                    return -EBUSY;
                }
                struct tmpfs_node *dtn = (struct tmpfs_node *)dst_vn->priv;
                if (dtn->children != NULL) {
                    return -ENOTEMPTY;
                }
            }
            *new_pp = dst_e->next;
            kfree(dst_e);
            dst_vn->refcount--;
            if (dst_vn->refcount <= 0 && dst_vn->ops && dst_vn->ops->release) {
                dst_vn->ops->release(dst_vn);
            }
            break;
        }
        new_pp = &(*new_pp)->next;
    }

    // Re-locate old_pp in case old_dir == new_dir and list head changed.
    old_pp = &old_tn->children;
    while (*old_pp && *old_pp != old_e) {
        old_pp = &(*old_pp)->next;
    }
    if (*old_pp == old_e) {
        *old_pp = old_e->next;
    }

    str_ncpy(old_e->name, new_name, VFS_MAX_NAME);
    old_e->next = new_tn->children;
    new_tn->children = old_e;
    return 0;
}

static ssize_t tmpfs_dir_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    struct tmpfs_node *tn = (struct tmpfs_node *)dir->priv;
    uint8_t *out = (uint8_t *)buf;
    size_t written = 0;
    size_t idx = 0;

    for (struct tmpfs_entry *e = tn->children; e; e = e->next, idx++) {
        if (idx < *offset) {
            continue;
        }
        size_t name_len = str_len(e->name);
        size_t reclen = align_up(offsetof(struct linux_dirent64, d_name) + name_len + 1, 8);
        if (written + reclen > len) {
            break;
        }
        struct linux_dirent64 *de = (struct linux_dirent64 *)(out + written);
        de->d_ino = e->vnode ? e->vnode->ino : 0;
        de->d_off = (int64_t)(idx + 1);
        de->d_reclen = (uint16_t)reclen;
        if (e->vnode && e->vnode->type == VNODE_DIR) {
            de->d_type = DT_DIR;
        } else if (e->vnode && e->vnode->type == VNODE_CHARDEV) {
            de->d_type = DT_CHR;
        } else {
            de->d_type = DT_REG;
        }
        memcpy(de->d_name, e->name, name_len + 1);
        written += reclen;
        *offset = idx + 1;
    }

    return (ssize_t)written;
}

static const struct vnode_ops tmpfs_file_ops = {
    .read = tmpfs_file_read,
    .write = tmpfs_file_write,
    .truncate = tmpfs_file_truncate,
    .release = tmpfs_vnode_release,
};

static const struct vnode_ops tmpfs_dir_ops = {
    .lookup = tmpfs_dir_lookup,
    .create = tmpfs_dir_create,
    .unlink = tmpfs_dir_unlink,
    .rename = tmpfs_dir_rename,
    .getdents64 = tmpfs_dir_getdents64,
    .release = tmpfs_vnode_release,
};

// ===== Path Normalization & Resolution =====

#define VFS_MAX_DEPTH 32

int vfs_normalize_path(const char *cwd, const char *path, char *out, size_t out_size)
{
    if (!path || path[0] == '\0' || !out || out_size < 2) {
        return -EINVAL;
    }

    char comps[VFS_MAX_DEPTH][VFS_MAX_NAME];
    int depth = 0;

    const char *sources[2];
    int nsrc = 0;
    if (path[0] != '/') {
        sources[nsrc++] = (cwd && cwd[0]) ? cwd : "/";
    }
    sources[nsrc++] = path;

    for (int s = 0; s < nsrc; s++) {
        const char *p = sources[s];
        while (*p) {
            while (*p == '/') {
                p++;
            }
            if (*p == '\0') {
                break;
            }
            const char *start = p;
            while (*p && *p != '/') {
                p++;
            }
            size_t len = (size_t)(p - start);
            if (len >= VFS_MAX_NAME) {
                return -EINVAL;
            }
            if (len == 1 && start[0] == '.') {
                continue;
            }
            if (len == 2 && start[0] == '.' && start[1] == '.') {
                if (depth > 0) {
                    depth--;
                }
                continue;
            }
            if (depth >= VFS_MAX_DEPTH) {
                return -EINVAL;
            }
            memcpy(comps[depth], start, len);
            comps[depth][len] = '\0';
            depth++;
        }
    }

    if (depth == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }

    size_t pos = 0;
    for (int i = 0; i < depth; i++) {
        size_t len = str_len(comps[i]);
        if (pos + 1 + len + 1 > out_size) {
            return -ERANGE;
        }
        out[pos++] = '/';
        memcpy(out + pos, comps[i], len);
        pos += len;
    }
    out[pos] = '\0';
    return 0;
}

static int vfs_resolve_parent(const char *path, struct vnode **out_parent, char *out_leaf)
{
    char norm[VFS_PATH_MAX];
    int nerr = vfs_normalize_path("/", path, norm, sizeof(norm));
    if (nerr != 0) {
        return nerr;
    }

    struct vnode *cur = root_vnode;
    const char *p = norm;
    while (*p == '/') {
        p++;
    }

    if (*p == '\0') {
        // Root path "/"
        *out_parent = root_vnode;
        out_leaf[0] = '\0';
        return 0;
    }

    while (*p) {
        const char *start = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        while (*p == '/') {
            p++;
        }

        if (len >= VFS_MAX_NAME) {
            return -EINVAL;
        }

        char comp[VFS_MAX_NAME];
        memcpy(comp, start, len);
        comp[len] = '\0';

        if (*p == '\0') {
            *out_parent = cur;
            str_ncpy(out_leaf, comp, VFS_MAX_NAME);
            return 0;
        }

        if (cur->type != VNODE_DIR || !cur->ops || !cur->ops->lookup) {
            return -ENOTDIR;
        }
        cur = cur->ops->lookup(cur, comp);
        if (!cur) {
            return -ENOENT;
        }
    }

    return -EINVAL;
}

static struct vnode *vfs_lookup_path(const char *path)
{
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    if (vfs_resolve_parent(path, &parent, leaf) != 0) {
        return NULL;
    }
    if (leaf[0] == '\0') {
        return parent;
    }
    if (parent->type != VNODE_DIR || !parent->ops || !parent->ops->lookup) {
        return NULL;
    }
    return parent->ops->lookup(parent, leaf);
}

// ===== Public VFS API =====

static int mkdir_locked(const char *path)
{
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    int err = vfs_resolve_parent(path, &parent, leaf);
    if (err != 0) {
        return err;
    }
    if (leaf[0] == '\0') {
        return -EEXIST;
    }
    if (parent->type != VNODE_DIR || !parent->ops || !parent->ops->lookup || !parent->ops->create) {
        return -ENOTDIR;
    }
    if (parent->ops->lookup(parent, leaf)) {
        return -EEXIST;
    }
    if (!parent->ops->create(parent, leaf, VNODE_DIR)) {
        return -ENOSPC;
    }
    return 0;
}

static int unlink_locked(const char *path, bool is_dir)
{
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    int err = vfs_resolve_parent(path, &parent, leaf);
    if (err != 0) {
        return err;
    }
    if (leaf[0] == '\0') {
        return -EBUSY;
    }
    if (parent->type != VNODE_DIR || !parent->ops) {
        return -ENOTDIR;
    }
    if (!parent->ops->unlink) {
        return -ENOSYS;
    }
    return parent->ops->unlink(parent, leaf, is_dir);
}

static int rename_locked(const char *old_path, const char *new_path)
{
    struct vnode *old_parent = NULL;
    struct vnode *new_parent = NULL;
    char old_leaf[VFS_MAX_NAME];
    char new_leaf[VFS_MAX_NAME];

    int err = vfs_resolve_parent(old_path, &old_parent, old_leaf);
    if (err != 0) {
        return err;
    }
    err = vfs_resolve_parent(new_path, &new_parent, new_leaf);
    if (err != 0) {
        return err;
    }
    if (old_leaf[0] == '\0' || new_leaf[0] == '\0') {
        return -EBUSY;
    }
    if (old_parent->type != VNODE_DIR || new_parent->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    if (!old_parent->ops || !old_parent->ops->rename) {
        return -ENOSYS;
    }
    return old_parent->ops->rename(old_parent, old_leaf, new_parent, new_leaf);
}

int vfs_register_ro_file(const char *path, const void *data, size_t size)
{
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    int err = vfs_resolve_parent(path, &parent, leaf);
    if (err != 0) {
        return err;
    }
    if (leaf[0] == '\0' || parent->type != VNODE_DIR || !parent->ops || !parent->ops->create) {
        return -EINVAL;
    }
    if (parent->ops->lookup(parent, leaf)) {
        return -EEXIST;
    }

    struct vnode *vn = parent->ops->create(parent, leaf, VNODE_FILE);
    struct tmpfs_node *tn = (struct tmpfs_node *)vn->priv;
    tn->data = (uint8_t *)(uintptr_t)data;
    tn->capacity = size;
    tn->readonly = true;
    vn->size = size;
    vn->mode = S_IFREG | 0555;
    return 0;
}

static void register_chardev(const char *path, const struct vnode_ops *ops)
{
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    if (vfs_resolve_parent(path, &parent, leaf) != 0) {
        PANIC("vfs: failed to resolve %s", path);
    }
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    vn->type = VNODE_CHARDEV;
    vn->ino = next_ino++;
    vn->mode = S_IFCHR | 0666;
    vn->ops = ops;
    vn->refcount = 1;
    tmpfs_dir_link(parent, leaf, vn);
}

int vfs_mount_vnode(const char *path, struct vnode *target)
{
    if (!target) {
        return -EINVAL;
    }
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    int err = vfs_resolve_parent(path, &parent, leaf);
    if (err != 0 || leaf[0] == '\0' || parent->type != VNODE_DIR) {
        return err != 0 ? err : -EINVAL;
    }
    struct tmpfs_node *tn = (struct tmpfs_node *)parent->priv;
    for (struct tmpfs_entry *e = tn->children; e; e = e->next) {
        if (strcmp(e->name, leaf) == 0) {
            e->vnode = target;
            return 0;
        }
    }
    tmpfs_dir_link(parent, leaf, target);
    return 0;
}

void vfs_init(void)
{
    root_vnode = tmpfs_alloc_vnode(VNODE_DIR);
    vfs_mkdir("/dev");
    vfs_mkdir("/tmp");
    register_chardev("/dev/console", &tty_ops);
    register_chardev("/dev/tty", &tty_ops);
    register_chardev("/dev/null", &null_ops);
}

short vfs_poll_events(struct file *f, short events)
{
    if (!f || !f->vnode) {
        return POLLNVAL;
    }
    switch (f->vnode->type) {
    case VNODE_CHARDEV:
        if (f->vnode->ops == &tty_ops) {
            return tty_poll_events(events);
        }
        break;
    case VNODE_PIPE: {
        struct pipe_buf *pb = (struct pipe_buf *)f->vnode->priv;
        short revents = 0;
        spin_lock(&pb->lock);
        if (f->vnode->ops == &pipe_read_ops) {
            if (pb->count > 0) {
                revents |= (short)(events & POLLIN);
            }
            if (pb->write_closed) {
                revents |= POLLHUP;
            }
        } else {
            if (pb->read_closed) {
                revents |= POLLERR;
            } else if (pb->count < PIPE_BUF_SIZE) {
                revents |= (short)(events & POLLOUT);
            }
        }
        spin_unlock(&pb->lock);
        return revents;
    }
    case VNODE_SOCKET:
        return net_socket_poll(f->vnode, events);
    default:
        break;
    }
    return (short)(events & (POLLIN | POLLOUT)); // Files and directories never block
}

static struct file *open_locked(const char *path, int flags, int *out_err)
{
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    int err = vfs_resolve_parent(path, &parent, leaf);
    if (err != 0) {
        if (out_err) *out_err = err;
        return NULL;
    }

    if (parent->type != VNODE_DIR || !parent->ops || !parent->ops->lookup) {
        if (out_err) *out_err = -ENOTDIR;
        return NULL;
    }

    struct vnode *vn = (leaf[0] == '\0') ? parent : parent->ops->lookup(parent, leaf);
    if (vn) {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
            if (out_err) *out_err = -EEXIST;
            return NULL;
        }
    } else {
        if ((flags & O_CREAT) && parent->ops->create) {
            vn = parent->ops->create(parent, leaf, VNODE_FILE);
            if (!vn) {
                if (out_err) *out_err = -ENOSPC;
                return NULL;
            }
        } else {
            if (out_err) *out_err = -ENOENT;
            return NULL;
        }
    }

    if ((flags & O_DIRECTORY) && vn->type != VNODE_DIR) {
        if (out_err) *out_err = -ENOTDIR;
        return NULL;
    }

    if (vn->type == VNODE_DIR &&
        (((flags & O_ACCMODE) != O_RDONLY) || (flags & O_TRUNC))) {
        if (out_err) *out_err = -EISDIR;
        return NULL;
    }

    if ((flags & O_TRUNC) && vn->type == VNODE_FILE && vn->ops && vn->ops->truncate) {
        int terr = vn->ops->truncate(vn, 0);
        if (terr != 0) {
            if (out_err) *out_err = terr;
            return NULL;
        }
    }

    struct file *f = (struct file *)kzalloc(sizeof(struct file));
    f->vnode = vn;
    f->offset = (flags & O_APPEND) ? vn->size : 0;
    f->flags = flags;
    f->refcount = 1;
    vn->refcount++;
    if (out_err) *out_err = 0;
    return f;
}

struct file *vfs_dup(struct file *f)
{
    if (!f) {
        return NULL;
    }
    __atomic_fetch_add(&f->refcount, 1, __ATOMIC_RELAXED);
    return f;
}

struct file *vfs_file_from_vnode(struct vnode *vn, int flags)
{
    if (!vn) {
        return NULL;
    }
    struct file *f = (struct file *)kzalloc(sizeof(struct file));
    f->vnode = vn;
    f->offset = 0;
    f->flags = flags;
    f->refcount = 1;
    return f;
}

void vfs_close(struct file *f)
{
    if (!f || __atomic_sub_fetch(&f->refcount, 1, __ATOMIC_ACQ_REL) > 0) {
        return;
    }
    struct vnode *vn = f->vnode;
    if (vn) {
        bool fs = is_fs_vnode(vn);
        if (fs) {
            mutex_lock(&fs_mutex);
        }
        if (__atomic_sub_fetch(&vn->refcount, 1, __ATOMIC_ACQ_REL) <= 0 && vn->ops && vn->ops->release) {
            vn->ops->release(vn);
        }
        if (fs) {
            mutex_unlock(&fs_mutex);
        }
    }
    kfree(f);
}

ssize_t vfs_pread(struct file *f, void *buf, size_t len, size_t offset)
{
    if ((f->flags & O_ACCMODE) == O_WRONLY) {
        return -EBADF;
    }
    if (f->vnode->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (!f->vnode->ops || !f->vnode->ops->read) {
        return -EINVAL;
    }
    if (!is_fs_vnode(f->vnode)) {
        return f->vnode->ops->read(f->vnode, offset, buf, len, f->flags);
    }
    mutex_lock(&fs_mutex);
    ssize_t n = f->vnode->ops->read(f->vnode, offset, buf, len, f->flags);
    mutex_unlock(&fs_mutex);
    return n;
}

static ssize_t write_at(struct file *f, const void *buf, size_t len, size_t *offset, bool append)
{
    if ((f->flags & O_ACCMODE) == O_RDONLY) {
        return -EBADF;
    }
    if (!f->vnode->ops || !f->vnode->ops->write) {
        return -EINVAL;
    }
    if (!is_fs_vnode(f->vnode)) {
        return f->vnode->ops->write(f->vnode, *offset, buf, len, f->flags);
    }
    mutex_lock(&fs_mutex);
    if (append) {
        *offset = f->vnode->size;
    }
    ssize_t n = f->vnode->ops->write(f->vnode, *offset, buf, len, f->flags);
    if (n > 0) {
        *offset += (size_t)n;
    }
    mutex_unlock(&fs_mutex);
    return n;
}

ssize_t vfs_pwrite(struct file *f, const void *buf, size_t len, size_t offset)
{
    return write_at(f, buf, len, &offset, false);
}

ssize_t vfs_read(struct file *f, void *buf, size_t len)
{
    ssize_t n = vfs_pread(f, buf, len, f->offset);
    if (n > 0 && f->vnode->type == VNODE_FILE) {
        f->offset += (size_t)n;
    }
    return n;
}

ssize_t vfs_write(struct file *f, const void *buf, size_t len)
{
    return write_at(f, buf, len, &f->offset, (f->flags & O_APPEND) != 0);
}

int64_t vfs_lseek(struct file *f, int64_t offset, int whence)
{
    if (!f || !f->vnode || f->vnode->type != VNODE_FILE) {
        return -ESPIPE;
    }
    int64_t base = 0;
    if (whence == SEEK_SET) {
        base = 0;
    } else if (whence == SEEK_CUR) {
        base = (int64_t)f->offset;
    } else if (whence == SEEK_END) {
        base = (int64_t)f->vnode->size;
    } else {
        return -EINVAL;
    }

    int64_t next = base + offset;
    if (next < 0) {
        return -EINVAL;
    }
    f->offset = (size_t)next;
    return next;
}

static void vfs_fill_stat(struct vnode *vn, struct linux_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = 1;
    st->st_size = (int64_t)vn->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((vn->size + 511) / 512);
}

int vfs_fstat(struct file *f, struct linux_stat *st)
{
    if (!f || !f->vnode || !st) {
        return -EINVAL;
    }
    vfs_fill_stat(f->vnode, st);
    return 0;
}

static int stat_locked(const char *path, struct linux_stat *st)
{
    if (!path || !st) {
        return -EINVAL;
    }
    struct vnode *vn = vfs_lookup_path(path);
    if (!vn) {
        return -ENOENT;
    }
    vfs_fill_stat(vn, st);
    return 0;
}

static int ftruncate_locked(struct file *f, size_t new_size)
{
    if (!f || !f->vnode) {
        return -EBADF;
    }
    if (f->vnode->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (f->vnode->type != VNODE_FILE || !f->vnode->ops || !f->vnode->ops->truncate) {
        return -EINVAL;
    }
    return f->vnode->ops->truncate(f->vnode, new_size);
}

static int truncate_locked(const char *path, size_t new_size)
{
    struct vnode *vn = vfs_lookup_path(path);
    if (!vn) {
        return -ENOENT;
    }
    if (vn->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (vn->type != VNODE_FILE || !vn->ops || !vn->ops->truncate) {
        return -EINVAL;
    }
    return vn->ops->truncate(vn, new_size);
}

static bool is_dir_locked(const char *path)
{
    struct vnode *vn = vfs_lookup_path(path);
    return vn != NULL && vn->type == VNODE_DIR;
}

static ssize_t getdents64_locked(struct file *f, void *buf, size_t len)
{
    if (!f || !f->vnode || f->vnode->type != VNODE_DIR ||
        !f->vnode->ops || !f->vnode->ops->getdents64) {
        return -ENOTDIR;
    }
    return f->vnode->ops->getdents64(f->vnode, &f->offset, buf, len);
}

static int read_file_all_locked(const char *path, void **out_buf, size_t *out_size)
{
    struct vnode *vn = vfs_lookup_path(path);
    if (!vn) {
        return -ENOENT;
    }
    if (vn->type != VNODE_FILE || !vn->ops || !vn->ops->read) {
        return -EINVAL;
    }
    if (vn->size == 0) {
        return -EINVAL;
    }
    size_t pages = align_up(vn->size, PAGE_SIZE) / PAGE_SIZE;
    void *buf = (void *)(uintptr_t)alloc_pages(pages);
    ssize_t n = vn->ops->read(vn, 0, buf, vn->size, 0);
    if (n < 0 || (size_t)n != vn->size) {
        free_pages((paddr_t)(uintptr_t)buf, pages);
        return -EIO;
    }
    *out_buf = buf;
    *out_size = vn->size;
    (void)str_len;
    return 0;
}

void vfs_free_file_buf(void *buf, size_t size)
{
    if (!buf || size == 0) {
        return;
    }
    size_t pages = align_up(size, PAGE_SIZE) / PAGE_SIZE;
    free_pages((paddr_t)(uintptr_t)buf, pages);
}

// ===== Locked entry points =====

int vfs_mkdir(const char *path)
{
    mutex_lock(&fs_mutex);
    int ret = mkdir_locked(path);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_unlink(const char *path, bool is_dir)
{
    mutex_lock(&fs_mutex);
    int ret = unlink_locked(path, is_dir);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_rename(const char *old_path, const char *new_path)
{
    mutex_lock(&fs_mutex);
    int ret = rename_locked(old_path, new_path);
    mutex_unlock(&fs_mutex);
    return ret;
}

struct file *vfs_open(const char *path, int flags, int *out_err)
{
    mutex_lock(&fs_mutex);
    struct file *ret = open_locked(path, flags, out_err);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_stat(const char *path, struct linux_stat *st)
{
    mutex_lock(&fs_mutex);
    int ret = stat_locked(path, st);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_ftruncate(struct file *f, size_t new_size)
{
    mutex_lock(&fs_mutex);
    int ret = ftruncate_locked(f, new_size);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_truncate(const char *path, size_t new_size)
{
    mutex_lock(&fs_mutex);
    int ret = truncate_locked(path, new_size);
    mutex_unlock(&fs_mutex);
    return ret;
}

ssize_t vfs_getdents64(struct file *f, void *buf, size_t len)
{
    mutex_lock(&fs_mutex);
    ssize_t ret = getdents64_locked(f, buf, len);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_read_file_all(const char *path, void **out_buf, size_t *out_size)
{
    mutex_lock(&fs_mutex);
    int ret = read_file_all_locked(path, out_buf, out_size);
    mutex_unlock(&fs_mutex);
    return ret;
}

bool vfs_is_dir(const char *path)
{
    mutex_lock(&fs_mutex);
    bool ret = is_dir_locked(path);
    mutex_unlock(&fs_mutex);
    return ret;
}
