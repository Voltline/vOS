// FILE: kernel/vfs.c
// Abstract VFS core with in-memory tmpfs and /dev character devices

#include "vfs.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "trap.h"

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

// ===== Character Devices (/dev/console, /dev/null) =====

static int uart0_getc_blocking(void)
{
    for (;;) {
        if ((*UART0_LSR) & UART_LSR_DR) {
            return (int)(*UART0_RBR);
        }
        // Yield while waiting for serial input without enabling nested S-mode traps.
        proc_yield();
    }
}

static ssize_t console_read(struct vnode *vn, size_t offset, void *buf, size_t len)
{
    (void)vn;
    (void)offset;
    if (len == 0) {
        return 0;
    }

    char *out = (char *)buf;
    size_t pos = 0;

    while (pos < len) {
        int ch = uart0_getc_blocking();
        if (ch == 0x04) { // Ctrl-D -> EOF
            break;
        }
        if (ch == '\r') {
            ch = '\n';
        }
        if (ch == 0x7f || ch == '\b') { // Backspace / DEL
            if (pos > 0) {
                pos--;
                puts("\b \b");
            }
            continue;
        }
        putchar((char)ch);
        out[pos++] = (char)ch;
        if (ch == '\n') {
            break;
        }
    }
    return (ssize_t)pos;
}

static ssize_t console_write(struct vnode *vn, size_t offset, const void *buf, size_t len)
{
    (void)vn;
    (void)offset;
    const char *s = (const char *)buf;
    for (size_t i = 0; i < len; i++) {
        putchar(s[i]);
    }
    return (ssize_t)len;
}

static const struct vnode_ops console_ops = {
    .read = console_read,
    .write = console_write,
};

static ssize_t null_read(struct vnode *vn, size_t offset, void *buf, size_t len)
{
    (void)vn;
    (void)offset;
    (void)buf;
    (void)len;
    return 0;
}

static ssize_t null_write(struct vnode *vn, size_t offset, const void *buf, size_t len)
{
    (void)vn;
    (void)offset;
    (void)buf;
    return (ssize_t)len;
}

static const struct vnode_ops null_ops = {
    .read = null_read,
    .write = null_write,
};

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

static ssize_t tmpfs_file_read(struct vnode *vn, size_t offset, void *buf, size_t len)
{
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

static ssize_t tmpfs_file_write(struct vnode *vn, size_t offset, const void *buf, size_t len)
{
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

static int tmpfs_file_truncate(struct vnode *vn, size_t new_size)
{
    struct tmpfs_node *tn = (struct tmpfs_node *)vn->priv;
    if (tn->readonly) {
        return -EACCES;
    }
    if (new_size < vn->size && tn->data) {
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
};

static const struct vnode_ops tmpfs_dir_ops = {
    .lookup = tmpfs_dir_lookup,
    .create = tmpfs_dir_create,
    .getdents64 = tmpfs_dir_getdents64,
};

// ===== Path Resolution =====

static int vfs_resolve_parent(const char *path, struct vnode **out_parent, char *out_leaf)
{
    if (!path || path[0] == '\0') {
        return -EINVAL;
    }

    struct vnode *cur = root_vnode;
    const char *p = path;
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

int vfs_mkdir(const char *path)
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
    parent->ops->create(parent, leaf, VNODE_DIR);
    return 0;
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
    register_chardev("/dev/console", &console_ops);
    register_chardev("/dev/null", &null_ops);
}

struct file *vfs_open(const char *path, int flags, int *out_err)
{
    struct vnode *parent = NULL;
    char leaf[VFS_MAX_NAME];
    int err = vfs_resolve_parent(path, &parent, leaf);
    if (err != 0) {
        if (out_err) *out_err = err;
        return NULL;
    }

    struct vnode *vn = (leaf[0] == '\0') ? parent : parent->ops->lookup(parent, leaf);
    if (!vn) {
        if ((flags & O_CREAT) && parent->type == VNODE_DIR && parent->ops->create) {
            vn = parent->ops->create(parent, leaf, VNODE_FILE);
        } else {
            if (out_err) *out_err = -ENOENT;
            return NULL;
        }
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
    f->refcount++;
    return f;
}

void vfs_close(struct file *f)
{
    if (!f) {
        return;
    }
    f->refcount--;
    if (f->refcount <= 0) {
        if (f->vnode) {
            f->vnode->refcount--;
        }
        kfree(f);
    }
}

ssize_t vfs_read(struct file *f, void *buf, size_t len)
{
    if (!f || !f->vnode || !f->vnode->ops || !f->vnode->ops->read) {
        return -EINVAL;
    }
    ssize_t n = f->vnode->ops->read(f->vnode, f->offset, buf, len);
    if (n > 0 && f->vnode->type == VNODE_FILE) {
        f->offset += (size_t)n;
    }
    return n;
}

ssize_t vfs_write(struct file *f, const void *buf, size_t len)
{
    if (!f || !f->vnode || !f->vnode->ops || !f->vnode->ops->write) {
        return -EINVAL;
    }
    if (f->flags & O_APPEND) {
        f->offset = f->vnode->size;
    }
    ssize_t n = f->vnode->ops->write(f->vnode, f->offset, buf, len);
    if (n > 0 && f->vnode->type == VNODE_FILE) {
        f->offset += (size_t)n;
    }
    return n;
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

int vfs_fstat(struct file *f, struct linux_stat *st)
{
    if (!f || !f->vnode || !st) {
        return -EINVAL;
    }
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = f->vnode->ino;
    st->st_mode = f->vnode->mode;
    st->st_nlink = 1;
    st->st_size = (int64_t)f->vnode->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((f->vnode->size + 511) / 512);
    return 0;
}

ssize_t vfs_getdents64(struct file *f, void *buf, size_t len)
{
    if (!f || !f->vnode || f->vnode->type != VNODE_DIR ||
        !f->vnode->ops || !f->vnode->ops->getdents64) {
        return -ENOTDIR;
    }
    return f->vnode->ops->getdents64(f->vnode, &f->offset, buf, len);
}

int vfs_read_file_all(const char *path, void **out_buf, size_t *out_size)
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
    void *buf = kmalloc(vn->size);
    ssize_t n = vn->ops->read(vn, 0, buf, vn->size);
    if (n < 0 || (size_t)n != vn->size) {
        kfree(buf);
        return -EIO;
    }
    *out_buf = buf;
    *out_size = vn->size;
    (void)str_len;
    return 0;
}
