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

// ===== Character Devices (/dev/console, /dev/tty, /dev/null) =====

static struct linux_termios tty_termios = {
    .c_iflag = TERMIOS_ICRNL,
    .c_oflag = TERMIOS_OPOST | TERMIOS_ONLCR,
    .c_cflag = 0000060U | 0000200U, // CS8 | CREAD
    .c_lflag = TERMIOS_ISIG | TERMIOS_ICANON | TERMIOS_ECHO | TERMIOS_ECHOE | TERMIOS_ECHOK,
    .c_line = 0,
    .c_cc = {
        [0] = 0x03, // VINTR  (^C)
        [1] = 0x1c, // VQUIT  (^\)
        [2] = 0x7f, // VERASE (DEL)
        [3] = 0x15, // VKILL  (^U)
        [4] = 0x04, // VEOF   (^D)
        [5] = 0,    // VTIME
        [6] = 1,    // VMIN
        [8] = 0x11, // VSTART (^Q)
        [9] = 0x13, // VSTOP  (^S)
        [10] = 0x1a // VSUSP  (^Z)
    },
};

static struct linux_winsize tty_winsize = {
    .ws_row = 24,
    .ws_col = 80,
    .ws_xpixel = 0,
    .ws_ypixel = 0,
};

static int tty_fg_pgid = 1;

static int uart0_getc_blocking(void)
{
    for (;;) {
        if ((*UART0_LSR) & UART_LSR_DR) {
            return (int)(*UART0_RBR);
        }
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
    bool canon = (tty_termios.c_lflag & TERMIOS_ICANON) != 0;
    bool echo = (tty_termios.c_lflag & TERMIOS_ECHO) != 0;
    bool isig = (tty_termios.c_lflag & TERMIOS_ISIG) != 0;
    bool icrnl = (tty_termios.c_iflag & TERMIOS_ICRNL) != 0;

    if (!canon) {
        // Raw / non-canonical mode (used by GNU readline): read at least 1 byte immediately.
        int ch = uart0_getc_blocking();
        if (isig && ch == (int)tty_termios.c_cc[0]) {
            if (tty_fg_pgid > 0) {
                proc_send_pgrp_signal(tty_fg_pgid, SIGINT);
            }
            return -EINTR;
        }
        if (icrnl && ch == '\r') {
            ch = '\n';
        }
        if (echo) {
            putchar((char)ch);
        }
        out[0] = (char)ch;
        size_t pos = 1;
        // Drain any immediately queued bytes (e.g. escape sequences) without blocking.
        while (pos < len && ((*UART0_LSR) & UART_LSR_DR)) {
            int next = (int)(*UART0_RBR);
            if (icrnl && next == '\r') {
                next = '\n';
            }
            if (echo) {
                putchar((char)next);
            }
            out[pos++] = (char)next;
        }
        return (ssize_t)pos;
    }

    size_t pos = 0;
    while (pos < len) {
        int ch = uart0_getc_blocking();
        if (isig && ch == (int)tty_termios.c_cc[0]) { // Ctrl-C
            if (echo) {
                puts("^C\n");
            }
            if (tty_fg_pgid > 0) {
                proc_send_pgrp_signal(tty_fg_pgid, SIGINT);
            }
            return -EINTR;
        }
        if (ch == (int)tty_termios.c_cc[4]) { // Ctrl-D -> EOF
            break;
        }
        if (icrnl && ch == '\r') {
            ch = '\n';
        }
        if (ch == 0x7f || ch == '\b') { // Backspace / DEL
            if (pos > 0) {
                pos--;
                if (echo) {
                    puts("\b \b");
                }
            }
            continue;
        }
        if (echo) {
            putchar((char)ch);
        }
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

// ===== Anonymous Pipes =====

#define PIPE_BUF_SIZE 4096

struct pipe_buf {
    uint8_t data[PIPE_BUF_SIZE];
    size_t read_pos;
    size_t write_pos;
    size_t count;
    bool read_closed;
    bool write_closed;
};

static ssize_t pipe_read(struct vnode *vn, size_t offset, void *buf, size_t len)
{
    (void)offset;
    if (len == 0) {
        return 0;
    }
    struct pipe_buf *pb = (struct pipe_buf *)vn->priv;
    while (pb->count == 0) {
        if (pb->write_closed) {
            return 0;
        }
        proc_yield();
    }

    uint8_t *dst = (uint8_t *)buf;
    size_t to_read = (len < pb->count) ? len : pb->count;
    for (size_t i = 0; i < to_read; i++) {
        dst[i] = pb->data[pb->read_pos];
        pb->read_pos = (pb->read_pos + 1) % PIPE_BUF_SIZE;
    }
    pb->count -= to_read;
    return (ssize_t)to_read;
}

static ssize_t pipe_write(struct vnode *vn, size_t offset, const void *buf, size_t len)
{
    (void)offset;
    if (len == 0) {
        return 0;
    }
    struct pipe_buf *pb = (struct pipe_buf *)vn->priv;
    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0;

    while (written < len) {
        if (pb->read_closed) {
            return written > 0 ? (ssize_t)written : -EPIPE;
        }
        while (pb->count == PIPE_BUF_SIZE) {
            if (pb->read_closed) {
                return written > 0 ? (ssize_t)written : -EPIPE;
            }
            proc_yield();
        }
        size_t space = PIPE_BUF_SIZE - pb->count;
        size_t chunk = (len - written < space) ? (len - written) : space;
        for (size_t i = 0; i < chunk; i++) {
            pb->data[pb->write_pos] = src[written + i];
            pb->write_pos = (pb->write_pos + 1) % PIPE_BUF_SIZE;
        }
        pb->count += chunk;
        written += chunk;
    }
    return (ssize_t)written;
}

static void pipe_read_release(struct vnode *vn)
{
    struct pipe_buf *pb = (struct pipe_buf *)vn->priv;
    if (pb) {
        pb->read_closed = true;
        if (pb->write_closed) {
            kfree(pb);
        }
    }
    kfree(vn);
}

static void pipe_write_release(struct vnode *vn)
{
    struct pipe_buf *pb = (struct pipe_buf *)vn->priv;
    if (pb) {
        pb->write_closed = true;
        if (pb->read_closed) {
            kfree(pb);
        }
    }
    kfree(vn);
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
    if (!parent->ops->create(parent, leaf, VNODE_DIR)) {
        return -ENOSPC;
    }
    return 0;
}

int vfs_unlink(const char *path, bool is_dir)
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

int vfs_rename(const char *old_path, const char *new_path)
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
    register_chardev("/dev/console", &console_ops);
    register_chardev("/dev/tty", &console_ops);
    register_chardev("/dev/null", &null_ops);
}

int tty_ioctl(struct file *f, unsigned long req, vaddr_t arg_va, paddr_t root_pt)
{
    if (!f || !f->vnode || f->vnode->type != VNODE_CHARDEV || f->vnode->ops != &console_ops) {
        return -ENOTTY;
    }

    switch (req) {
    case TCGETS:
        if (!copy_to_user(root_pt, arg_va, &tty_termios, sizeof(tty_termios))) {
            return -EFAULT;
        }
        return 0;
    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        struct linux_termios nt;
        if (!copy_from_user(root_pt, &nt, arg_va, sizeof(nt))) {
            return -EFAULT;
        }
        tty_termios = nt;
        return 0;
    }
    case TIOCGPGRP: {
        int32_t pgid = tty_fg_pgid;
        if (!copy_to_user(root_pt, arg_va, &pgid, sizeof(pgid))) {
            return -EFAULT;
        }
        return 0;
    }
    case TIOCSPGRP: {
        int32_t pgid = 0;
        if (!copy_from_user(root_pt, &pgid, arg_va, sizeof(pgid))) {
            return -EFAULT;
        }
        if (pgid <= 0) {
            return -EINVAL;
        }
        tty_fg_pgid = pgid;
        return 0;
    }
    case TIOCGWINSZ:
        if (!copy_to_user(root_pt, arg_va, &tty_winsize, sizeof(tty_winsize))) {
            return -EFAULT;
        }
        return 0;
    case TIOCSWINSZ: {
        struct linux_winsize ws;
        if (!copy_from_user(root_pt, &ws, arg_va, sizeof(ws))) {
            return -EFAULT;
        }
        tty_winsize = ws;
        return 0;
    }
    case FIONREAD: {
        int32_t avail = ((*UART0_LSR) & UART_LSR_DR) ? 1 : 0;
        if (!copy_to_user(root_pt, arg_va, &avail, sizeof(avail))) {
            return -EFAULT;
        }
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

short vfs_poll_events(struct file *f, short events)
{
    if (!f || !f->vnode) {
        return POLLNVAL;
    }
    short revents = 0;
    switch (f->vnode->type) {
    case VNODE_CHARDEV:
        if (f->vnode->ops == &console_ops) {
            if ((events & POLLIN) && ((*UART0_LSR) & UART_LSR_DR)) {
                revents |= POLLIN;
            }
            if (events & POLLOUT) {
                revents |= POLLOUT;
            }
        } else {
            revents |= (short)(events & (POLLIN | POLLOUT));
        }
        break;
    case VNODE_PIPE: {
        struct pipe_buf *pb = (struct pipe_buf *)f->vnode->priv;
        if (pb) {
            if ((events & POLLIN) && (pb->count > 0 || pb->write_closed)) {
                revents |= (pb->count > 0) ? POLLIN : POLLHUP;
            }
            if ((events & POLLOUT) && pb->count < PIPE_BUF_SIZE && !pb->read_closed) {
                revents |= POLLOUT;
            }
        }
        break;
    }
    default:
        revents |= (short)(events & (POLLIN | POLLOUT));
        break;
    }
    return revents;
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
    f->refcount++;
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
    if (!f) {
        return;
    }
    f->refcount--;
    if (f->refcount <= 0) {
        if (f->vnode) {
            f->vnode->refcount--;
            if (f->vnode->refcount <= 0 && f->vnode->ops && f->vnode->ops->release) {
                f->vnode->ops->release(f->vnode);
            }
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

int vfs_stat(const char *path, struct linux_stat *st)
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

int vfs_ftruncate(struct file *f, size_t new_size)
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

int vfs_truncate(const char *path, size_t new_size)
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

bool vfs_is_dir(const char *path)
{
    struct vnode *vn = vfs_lookup_path(path);
    return vn != NULL && vn->type == VNODE_DIR;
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
    size_t pages = align_up(vn->size, PAGE_SIZE) / PAGE_SIZE;
    void *buf = (void *)(uintptr_t)alloc_pages(pages);
    ssize_t n = vn->ops->read(vn, 0, buf, vn->size);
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
