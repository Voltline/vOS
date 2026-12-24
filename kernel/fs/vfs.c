// FILE: kernel/fs/vfs.c
// Virtual file system: path walking, permissions, mounts, and open files

#include "epoll.h"
#include "vfs.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "syscall.h"

#define NLINK_MAX 65000U

// Serializes all namespace and file data operations. Pipes, sockets, and devices have their
// own locks, because they can block.
static struct mutex fs_mutex = MUTEX_INIT("fs");
static struct vnode *root_vnode = NULL;

static size_t str_len(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

// ===== Page cache for mapped files =====

struct page_cache {
    struct vnode *vn;
    struct page_cache *next; // All caches, for reclaiming
    uint8_t **pages;
    uint8_t *dirty; // May have been modified through a shared mapping
    size_t slots;
    size_t used;
};

static struct page_cache *caches = NULL;
static size_t cached_pages = 0;

static uint8_t *cache_lookup(const struct vnode *vn, size_t index)
{
    return vn->cache && index < vn->cache->slots ? vn->cache->pages[index] : NULL;
}

static void cache_remove(struct page_cache *c, size_t index)
{
    free_page((paddr_t)(uintptr_t)c->pages[index]);
    c->pages[index] = NULL;
    c->dirty[index] = 0;
    c->used--;
    cached_pages--;
}

// Drop the pages from `index` on; existing mappings keep theirs.
static void cache_drop_from(struct vnode *vn, size_t index)
{
    struct page_cache *c = vn->cache;
    if (!c) {
        return;
    }
    for (size_t i = index; i < c->slots; i++) {
        if (c->pages[i]) {
            cache_remove(c, i);
        }
    }
    if (c->used == 0) {
        struct page_cache **pp = &caches;
        while (*pp != c) {
            pp = &(*pp)->next;
        }
        *pp = c->next;
        kfree(c->pages);
        kfree(c->dirty);
        kfree(c);
        vn->cache = NULL;
    }
}

static void shrink_locked(size_t target)
{
    struct page_cache *next;
    for (struct page_cache *c = caches; c && target > 0; c = next) {
        next = c->next;
        for (size_t i = 0; i < c->slots && target > 0; i++) {
            if (c->pages[i] && !c->dirty[i] && page_refs((paddr_t)(uintptr_t)c->pages[i]) == 1) {
                cache_remove(c, i);
                target--;
            }
        }
        if (c->used == 0) {
            cache_drop_from(c->vn, 0);
        }
    }
}

static int cache_load(struct vnode *vn, size_t index, uint8_t **out)
{
    uint8_t *page = cache_lookup(vn, index);
    if (page) {
        *out = page;
        return 0;
    }
    if (pmm_free_pages() < 2048) {
        shrink_locked(256);
        if (pmm_free_pages() < 1024) {
            return -ENOMEM;
        }
    }
    page = (uint8_t *)(uintptr_t)alloc_pages_try(1);
    if (!page) {
        return -ENOMEM;
    }
    if (vn->ops->read(vn, index * PAGE_SIZE, page, PAGE_SIZE, 0) < 0) {
        free_page((paddr_t)(uintptr_t)page);
        return -EIO;
    }
    struct page_cache *c = vn->cache;
    if (!c) {
        c = (struct page_cache *)kzalloc(sizeof(*c));
        c->vn = vn;
        c->next = caches;
        caches = c;
        vn->cache = c;
    }
    if (index >= c->slots) {
        size_t slots = align_up(vn->size, PAGE_SIZE) / PAGE_SIZE;
        slots = slots > index ? slots : index + 1;
        uint8_t **pages = (uint8_t **)kzalloc(slots * sizeof(*pages));
        uint8_t *dirty = (uint8_t *)kzalloc(slots);
        if (c->slots) {
            memcpy(pages, c->pages, c->slots * sizeof(*pages));
            memcpy(dirty, c->dirty, c->slots);
        }
        kfree(c->pages);
        kfree(c->dirty);
        c->pages = pages;
        c->dirty = dirty;
        c->slots = slots;
    }
    c->pages[index] = page;
    c->used++;
    cached_pages++;
    *out = page;
    return 0;
}

int vfs_get_pages(struct vnode *vn, size_t index, size_t count, paddr_t *out)
{
    int first_err = 0;
    mutex_lock(&fs_mutex);
    for (size_t i = 0; i < count; i++) {
        int err = -ENXIO;
        out[i] = 0;
        if ((index + i) * PAGE_SIZE < vn->size) {
            if (vn->ops->get_page) {
                err = vn->ops->get_page(vn, index + i, &out[i]);
            } else {
                uint8_t *page = NULL;
                err = cache_load(vn, index + i, &page);
                if (err == 0) {
                    out[i] = (paddr_t)(uintptr_t)page;
                    page_get(out[i]);
                }
            }
        }
        first_err = i == 0 ? err : first_err;
    }
    mutex_unlock(&fs_mutex);
    return first_err;
}

void vfs_mark_page_dirty(struct vnode *vn, size_t index)
{
    mutex_lock(&fs_mutex);
    if (cache_lookup(vn, index)) {
        vn->cache->dirty[index] = 1;
    }
    mutex_unlock(&fs_mutex);
}

// Write modified pages back to the file.
void vfs_sync_pages(struct vnode *vn)
{
    mutex_lock(&fs_mutex);
    struct page_cache *c = vn->cache;
    bool wrote = false;
    for (size_t i = 0; c && i < c->slots && i * PAGE_SIZE < vn->size; i++) {
        if (!c->dirty[i]) {
            continue;
        }
        size_t left = vn->size - i * PAGE_SIZE;
        vn->ops->write(vn, i * PAGE_SIZE, c->pages[i], left < PAGE_SIZE ? left : PAGE_SIZE, 0);
        // A page that is still mapped can be modified again without another fault.
        c->dirty[i] = page_refs((paddr_t)(uintptr_t)c->pages[i]) > 1;
        wrote = true;
    }
    if (wrote) {
        vn->mtime = vn->ctime = realtime_ns();
        if (vn->ops->sync) {
            vn->ops->sync(vn);
        }
    }
    mutex_unlock(&fs_mutex);
}

void vfs_shrink_page_cache(size_t target)
{
    mutex_lock(&fs_mutex);
    shrink_locked(target);
    mutex_unlock(&fs_mutex);
}

size_t vfs_page_cache_size(void)
{
    return cached_pages;
}

// Copy between a buffer and the cached pages of a file range. Pages that are not cached are
// skipped, because the file system itself has their contents.
static void cache_overlay(struct vnode *vn, size_t offset, uint8_t *buf, size_t len, bool to_cache)
{
    for (size_t done = 0; vn->cache && done < len;) {
        size_t off = (offset + done) % PAGE_SIZE;
        size_t n = PAGE_SIZE - off < len - done ? PAGE_SIZE - off : len - done;
        uint8_t *page = cache_lookup(vn, (offset + done) / PAGE_SIZE);
        if (page && to_cache) {
            memcpy(page + off, buf + done, n);
        } else if (page) {
            memcpy(buf + done, page + off, n);
        }
        done += n;
    }
}

static int truncate_file(struct vnode *vn, size_t new_size)
{
    int err = vn->ops->truncate(vn, new_size);
    if (err == 0 && vn->cache) {
        uint8_t *tail = new_size % PAGE_SIZE ? cache_lookup(vn, new_size / PAGE_SIZE) : NULL;
        if (tail) {
            memset(tail + new_size % PAGE_SIZE, 0, PAGE_SIZE - new_size % PAGE_SIZE);
        }
        cache_drop_from(vn, align_up(new_size, PAGE_SIZE) / PAGE_SIZE);
    }
    return err;
}

// ===== Vnodes =====

void vnode_init(struct vnode *vn, uint32_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFDIR:
        vn->type = VNODE_DIR;
        break;
    case S_IFLNK:
        vn->type = VNODE_SYMLINK;
        break;
    case S_IFCHR:
        vn->type = VNODE_CHARDEV;
        break;
    case S_IFIFO:
        vn->type = VNODE_PIPE;
        break;
    case S_IFSOCK:
        vn->type = VNODE_SOCKET;
        break;
    default:
        vn->type = VNODE_FILE;
        break;
    }
    vn->mode = mode;
    vn->refcount = 1;
    vn->atime = vn->mtime = vn->ctime = realtime_ns();
}

struct vnode *vnode_get(struct vnode *vn)
{
    __atomic_fetch_add(&vn->refcount, 1, __ATOMIC_RELAXED);
    return vn;
}

static bool drop_ref(struct vnode *vn)
{
    return __atomic_sub_fetch(&vn->refcount, 1, __ATOMIC_ACQ_REL) == 0 && vn->ops && vn->ops->release;
}

void vnode_put_locked(struct vnode *vn)
{
    if (drop_ref(vn)) {
        cache_drop_from(vn, 0);
        kfree(vn->path);
        vn->path = NULL;
        vn->ops->release(vn);
    }
}

void vnode_put(struct vnode *vn)
{
    if (vn && drop_ref(vn)) {
        // Only unlinked vnodes get here, so nobody can look this one up again.
        bool fs = vn->dev == DEV_DISK || vn->dev == DEV_TMPFS || vn->dev == DEV_PTS;
        if (fs) {
            mutex_lock(&fs_mutex);
        }
        cache_drop_from(vn, 0);
        kfree(vn->path);
        vn->path = NULL;
        vn->ops->release(vn);
        if (fs) {
            mutex_unlock(&fs_mutex);
        }
    }
}

static void sync_vnode(struct vnode *vn)
{
    if (vn->ops->sync) {
        vn->ops->sync(vn);
    }
}

static void touch(struct vnode *vn, bool modified)
{
    vn->ctime = realtime_ns();
    if (modified) {
        vn->mtime = vn->ctime;
    }
    sync_vnode(vn);
}

// ===== Permissions =====

static bool in_group(const struct proc_group *g, uint32_t gid, bool effective)
{
    if (gid == (effective ? g->egid : g->gid)) {
        return true;
    }
    for (int i = 0; i < g->ngroups; i++) {
        if (g->groups[i] == gid) {
            return true;
        }
    }
    return false;
}

static int check_access_as(const struct vnode *vn, int mask, bool effective)
{
    const struct proc_group *g = proc_current()->group;
    if (!g) {
        return 0; // Kernel boot code
    }
    uint32_t uid = effective ? g->euid : g->uid;
    if (uid == 0) {
        // The superuser may do anything except execute files nobody may execute.
        return (mask & X_OK) && vn->type != VNODE_DIR && !(vn->mode & 0111) ? -EACCES : 0;
    }
    uint32_t bits = uid == vn->uid ? vn->mode >> 6 : in_group(g, vn->gid, effective) ? vn->mode >> 3 : vn->mode;
    return ((uint32_t)mask & ~bits & 7) ? -EACCES : 0;
}

static int check_access(const struct vnode *vn, int mask)
{
    return check_access_as(vn, mask, true);
}

static bool is_owner(const struct vnode *vn)
{
    const struct proc_group *g = proc_current()->group;
    return !g || g->euid == 0 || g->euid == vn->uid;
}

static int may_delete(const struct vnode *dir, const struct vnode *vn)
{
    int err = check_access(dir, W_OK | X_OK);
    if (err == 0 && (dir->mode & S_ISVTX) && !is_owner(dir) && !is_owner(vn)) {
        err = -EPERM;
    }
    return err;
}

// ===== Path walking =====

struct walk {
    struct vnode *dir;  // Directory holding the last component
    struct vnode *vn;   // Result, or NULL if the last component does not exist
    bool must_be_dir;   // The path ended in a slash
    bool special;       // The last component is "/", ".", or ".."
    char last[VFS_NAME_MAX + 1];
};

static struct vnode *start_dir(struct vnode *at, const char *path)
{
    if (path[0] == '/') {
        return root_vnode;
    }
    if (at) {
        return at;
    }
    struct proc_group *g = proc_current()->group;
    return g && g->cwd ? g->cwd : root_vnode;
}

static struct vnode *walk_component(struct vnode *dir, const char *name)
{
    if (strcmp(name, ".") == 0) {
        return dir;
    }
    if (strcmp(name, "..") == 0) {
        return dir->parent;
    }
    struct vnode *vn = dir->ops->lookup(dir, name);
    if (vn && vn->type == VNODE_DIR) {
        vn->parent = dir;
        while (vn->mounted) {
            vn = vn->mounted;
        }
    }
    return vn;
}

// Replace the consumed part of `buf` with the symlink's target, keeping the unparsed `rest`.
static int expand_symlink(struct vnode *link, char *buf, const char *rest)
{
    char *joined = (char *)kmalloc(VFS_PATH_MAX);
    ssize_t n = link->ops->read(link, 0, joined, VFS_PATH_MAX, 0);
    size_t rest_len = str_len(rest);
    int err = n < 0 ? (int)n : n == 0 ? -ENOENT : (size_t)n + rest_len + 1 > VFS_PATH_MAX ? -ENAMETOOLONG : 0;
    if (err == 0) {
        memcpy(joined + n, rest, rest_len + 1);
        memcpy(buf, joined, (size_t)n + rest_len + 1);
    }
    kfree(joined);
    return err;
}

static int walk_buffer(struct vnode *cur, char *buf, bool follow, struct walk *w)
{
    const char *p = buf;
    int depth = 0;
    for (;;) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') { // Only slashes were left: "/", or a symlink to it
            w->dir = cur;
            w->vn = cur;
            w->special = true;
            return 0;
        }
        const char *start = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len > VFS_NAME_MAX) {
            return -ENAMETOOLONG;
        }
        memcpy(w->last, start, len);
        w->last[len] = '\0';
        const char *rest = p;
        while (*p == '/') {
            p++;
        }
        bool is_last = *p == '\0';
        bool slash = p != rest;

        if (cur->type != VNODE_DIR) {
            return -ENOTDIR;
        }
        int err = check_access(cur, X_OK);
        if (err != 0) {
            return err;
        }
        struct vnode *next = walk_component(cur, w->last);
        bool special = w->last[0] == '.' && (len == 1 || (len == 2 && w->last[1] == '.'));
        if (!next) {
            if (!is_last || special) {
                return -ENOENT;
            }
            w->dir = cur;
            w->vn = NULL;
            w->must_be_dir = slash;
            w->special = false;
            return 0;
        }
        if (next->type == VNODE_SYMLINK && (!is_last || slash || follow)) {
            if (++depth > VFS_SYMLINK_MAX_DEPTH) {
                return -ELOOP;
            }
            err = expand_symlink(next, buf, rest);
            if (err != 0) {
                return err;
            }
            p = buf;
            if (*p == '/') {
                cur = root_vnode;
            }
            continue;
        }
        if (is_last) {
            if (slash && next->type != VNODE_DIR) {
                return -ENOTDIR;
            }
            w->dir = cur;
            w->vn = next;
            w->must_be_dir = slash;
            w->special = special;
            return 0;
        }
        cur = next;
    }
}

static int walk_path(struct vnode *at, const char *path, bool follow, struct walk *w)
{
    size_t len = str_len(path);
    if (len == 0) {
        return -ENOENT;
    }
    if (len >= VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    char *buf = (char *)kmalloc(VFS_PATH_MAX);
    memcpy(buf, path, len + 1);
    int err = walk_buffer(start_dir(at, path), buf, follow, w);
    kfree(buf);
    return err;
}

// ===== Creating and removing names =====

static bool is_mount_point(struct vnode *dir, const char *name)
{
    struct vnode *vn = dir->ops->lookup(dir, name);
    return vn && vn->mounted;
}

// Create an inode named by `w`. The new vnode is borrowed from the directory.
static int create_node(struct walk *w, uint32_t mode, const char *target, struct vnode **out)
{
    struct vnode *dir = w->dir;
    if (w->vn) {
        return -EEXIST;
    }
    if (w->must_be_dir && (mode & S_IFMT) != S_IFDIR) {
        return -ENOENT;
    }
    int err = check_access(dir, W_OK | X_OK);
    if (err != 0) {
        return err;
    }
    if (dir->nlink == 0) {
        return -ENOENT; // The directory has been removed
    }
    if (!dir->ops->alloc) {
        return -EACCES;
    }
    if ((mode & S_IFMT) == S_IFDIR && dir->nlink >= NLINK_MAX) {
        return -EMLINK;
    }
    const struct proc_group *g = proc_current()->group;
    if (g && (mode & S_IFMT) != S_IFLNK) {
        mode &= ~g->umask;
    }
    struct vnode *vn = dir->ops->alloc(dir, mode);
    if (!vn) {
        return -ENOSPC;
    }
    vn->uid = g ? g->euid : 0;
    vn->gid = (dir->mode & S_ISGID) ? dir->gid : g ? g->egid : 0;
    if ((dir->mode & S_ISGID) && vn->type == VNODE_DIR) {
        vn->mode |= S_ISGID;
    }
    if (target) {
        size_t len = str_len(target);
        ssize_t n = vn->ops->write(vn, 0, target, len, 0);
        err = n == (ssize_t)len ? 0 : n < 0 ? (int)n : -ENOSPC;
    }
    if (err == 0) {
        err = dir->ops->add(dir, w->last, vn);
    }
    if (err != 0) {
        vnode_put_locked(vn);
        return err;
    }
    vn->nlink = 1;
    if (vn->type == VNODE_DIR) {
        vn->nlink = 2;
        vn->parent = dir;
        dir->nlink++;
    }
    sync_vnode(vn);
    touch(dir, true);
    if (out) {
        *out = vn;
    }
    return 0;
}

// A directory entry for `vn` in `dir` is gone; drop the link.
static void drop_link(struct vnode *dir, struct vnode *vn)
{
    if (vn->type == VNODE_DIR) {
        dir->nlink--;
        vn->nlink = 0;
        vn->parent = NULL;
    } else {
        vn->nlink--;
    }
    touch(vn, false);
    if (vn->nlink == 0) {
        vnode_put_locked(vn);
    }
}

static int mknod_locked(struct vnode *at, const char *path, uint32_t mode, const char *target)
{
    struct walk w;
    int err = walk_path(at, path, false, &w);
    return err != 0 ? err : create_node(&w, mode, target, NULL);
}

static int link_locked(struct vnode *old_at, const char *old_path, struct vnode *new_at,
                       const char *new_path, bool follow)
{
    struct walk w;
    int err = walk_path(old_at, old_path, follow, &w);
    if (err != 0) {
        return err;
    }
    struct vnode *vn = w.vn;
    if (!vn) {
        return -ENOENT;
    }
    if (vn->type == VNODE_DIR) {
        return -EPERM;
    }
    err = walk_path(new_at, new_path, false, &w);
    if (err != 0) {
        return err;
    }
    if (w.vn) {
        return -EEXIST;
    }
    if (w.must_be_dir) {
        return -ENOENT;
    }
    if (w.dir->dev != vn->dev || !w.dir->ops->add) {
        return -EXDEV;
    }
    if (vn->nlink >= NLINK_MAX) {
        return -EMLINK;
    }
    err = check_access(w.dir, W_OK | X_OK);
    if (err == 0) {
        err = w.dir->ops->add(w.dir, w.last, vn);
    }
    if (err == 0) {
        vn->nlink++;
        touch(vn, false);
        touch(w.dir, true);
    }
    return err;
}

static int unlink_locked(struct vnode *at, const char *path, bool is_dir)
{
    struct walk w;
    int err = walk_path(at, path, false, &w);
    if (err != 0) {
        return err;
    }
    if (!w.vn) {
        return -ENOENT;
    }
    if (w.special) {
        return !is_dir ? -EISDIR : w.vn == root_vnode ? -EBUSY : strcmp(w.last, "..") == 0 ? -ENOTEMPTY : -EINVAL;
    }
    if (is_dir != (w.vn->type == VNODE_DIR)) {
        return is_dir ? -ENOTDIR : -EISDIR;
    }
    err = may_delete(w.dir, w.vn);
    if (err != 0) {
        return err;
    }
    if (!w.dir->ops->remove || is_mount_point(w.dir, w.last)) {
        return -EBUSY;
    }
    if (is_dir && (!w.vn->ops->is_empty || !w.vn->ops->is_empty(w.vn))) {
        return -ENOTEMPTY;
    }
    err = w.dir->ops->remove(w.dir, w.last);
    if (err == 0) {
        drop_link(w.dir, w.vn);
        touch(w.dir, true);
    }
    return err;
}

static int rename_locked(struct walk *from, struct walk *to, bool no_replace)
{
    struct vnode *src = from->vn;
    struct vnode *dst = to->vn;
    if (!src) {
        return -ENOENT;
    }
    if (from->special || to->special) {
        return -EBUSY;
    }
    bool src_dir = src->type == VNODE_DIR;
    if ((to->must_be_dir || from->must_be_dir) && !src_dir) {
        return -ENOTDIR;
    }
    if (dst && no_replace) {
        return -EEXIST;
    }
    if (from->dir->dev != to->dir->dev || !from->dir->ops->remove) {
        return -EXDEV;
    }
    if (is_mount_point(from->dir, from->last) || (dst && is_mount_point(to->dir, to->last))) {
        return -EBUSY;
    }
    if (src == dst) {
        return 0; // Two links to the same file
    }
    for (struct vnode *d = to->dir; src_dir && d; d = d->parent == d ? NULL : d->parent) {
        if (d == src) {
            return -EINVAL; // A directory cannot move into itself
        }
    }
    int err = may_delete(from->dir, src);
    if (err == 0) {
        err = dst ? may_delete(to->dir, dst) : check_access(to->dir, W_OK | X_OK);
    }
    if (err == 0 && src_dir && from->dir != to->dir) {
        err = check_access(src, W_OK); // Its ".." changes
    }
    if (err != 0) {
        return err;
    }
    if (dst) {
        if (src_dir != (dst->type == VNODE_DIR)) {
            return src_dir ? -ENOTDIR : -EISDIR;
        }
        if (src_dir && !dst->ops->is_empty(dst)) {
            return -ENOTEMPTY;
        }
        err = to->dir->ops->replace(to->dir, to->last, src);
    } else {
        err = to->dir->ops->add(to->dir, to->last, src);
    }
    if (err != 0) {
        return err;
    }
    err = from->dir->ops->remove(from->dir, from->last);
    if (err != 0) {
        return err;
    }
    if (dst) {
        drop_link(to->dir, dst);
    }
    if (src_dir) {
        from->dir->nlink--;
        to->dir->nlink++;
        src->parent = to->dir;
    }
    touch(src, false);
    touch(from->dir, true);
    if (from->dir != to->dir) {
        touch(to->dir, true);
    }
    return 0;
}

int vfs_mkdirat(struct vnode *at, const char *path, uint32_t mode)
{
    mutex_lock(&fs_mutex);
    int ret = mknod_locked(at, path, S_IFDIR | (mode & (0777 | S_ISVTX)), NULL);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_mknodat(struct vnode *at, const char *path, uint32_t mode)
{
    uint32_t type = mode & S_IFMT;
    if (type == 0) {
        type = S_IFREG;
    }
    if (type != S_IFREG && type != S_IFIFO && type != S_IFSOCK) {
        return -EPERM;
    }
    mutex_lock(&fs_mutex);
    int ret = mknod_locked(at, path, type | (mode & 07777), NULL);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_mksock(const char *path, struct vnode **out)
{
    struct walk w;
    struct vnode *vn = NULL;
    mutex_lock(&fs_mutex);
    int ret = walk_path(NULL, path, false, &w);
    if (ret == 0) {
        ret = create_node(&w, S_IFSOCK | 0777, NULL, &vn);
    }
    if (ret == 0) {
        *out = vnode_get(vn);
    }
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_symlinkat(const char *target, struct vnode *at, const char *path)
{
    if (target[0] == '\0') {
        return -ENOENT;
    }
    mutex_lock(&fs_mutex);
    int ret = mknod_locked(at, path, S_IFLNK | 0777, target);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_linkat(struct vnode *old_at, const char *old_path, struct vnode *new_at,
               const char *new_path, bool follow)
{
    mutex_lock(&fs_mutex);
    int ret = link_locked(old_at, old_path, new_at, new_path, follow);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_unlinkat(struct vnode *at, const char *path, bool is_dir)
{
    mutex_lock(&fs_mutex);
    int ret = unlink_locked(at, path, is_dir);
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_renameat(struct vnode *old_at, const char *old_path, struct vnode *new_at,
                 const char *new_path, bool no_replace)
{
    struct walk from;
    struct walk to;
    mutex_lock(&fs_mutex);
    int ret = walk_path(old_at, old_path, false, &from);
    if (ret == 0) {
        ret = walk_path(new_at, new_path, false, &to);
    }
    if (ret == 0) {
        ret = rename_locked(&from, &to, no_replace);
    }
    mutex_unlock(&fs_mutex);
    return ret;
}

// ===== Lookup, mounts, and the current directory =====

int vfs_lookupat(struct vnode *at, const char *path, bool follow, struct vnode **out)
{
    struct walk w;
    mutex_lock(&fs_mutex);
    int ret = walk_path(at, path, follow, &w);
    if (ret == 0 && !w.vn) {
        ret = -ENOENT;
    }
    if (ret == 0) {
        *out = vnode_get(w.vn);
    }
    mutex_unlock(&fs_mutex);
    return ret;
}

int vfs_mount(const char *path, struct vnode *fs_root)
{
    if (!path) {
        root_vnode = fs_root;
        fs_root->parent = fs_root;
        return 0;
    }
    struct vnode *covered = NULL;
    int err = vfs_lookupat(NULL, path, true, &covered); // The mount keeps this reference
    if (err != 0) {
        return err;
    }
    if (covered->type != VNODE_DIR) {
        vnode_put(covered);
        return -ENOTDIR;
    }
    covered->mounted = fs_root;
    fs_root->covers = covered;
    fs_root->parent = covered->parent;
    return 0;
}

void vfs_init(void)
{
    if (vfs_mount("/dev", devfs_create_root()) != 0 ||
        vfs_mount("/tmp", tmpfs_create_root(S_ISVTX | 0777)) != 0 ||
        vfs_mount("/proc", procfs_create_root()) != 0) {
        PANIC("vfs_init: the root file system lacks /dev, /tmp, or /proc");
    }
}

int vfs_dir_path_locked(struct vnode *dir, char *buf, size_t size)
{
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    char *name = (char *)kmalloc(VFS_NAME_MAX + 1);
    size_t pos = VFS_PATH_MAX - 1;
    path[pos] = '\0';
    int err = 0;

    while (dir != root_vnode) {
        struct vnode *parent = dir->parent;
        if (!parent || !parent->ops->name_of ||
            !parent->ops->name_of(parent, dir->covers ? dir->covers : dir, name)) {
            err = -ENOENT; // Removed
            break;
        }
        size_t len = str_len(name);
        if (len + 1 > pos) {
            err = -ENAMETOOLONG;
            break;
        }
        pos -= len;
        memcpy(path + pos, name, len);
        path[--pos] = '/';
        dir = parent;
    }
    if (path[pos] == '\0') {
        path[--pos] = '/';
    }
    size_t len = VFS_PATH_MAX - pos;
    if (err == 0 && len > size) {
        err = -ERANGE;
    }
    if (err == 0) {
        memcpy(buf, path + pos, len);
        err = (int)len;
    }
    kfree(name);
    kfree(path);
    return err;
}

int vfs_getcwd(char *buf, size_t size)
{
    mutex_lock(&fs_mutex);
    int ret = vfs_dir_path_locked(start_dir(NULL, ""), buf, size);
    mutex_unlock(&fs_mutex);
    return ret;
}

// ===== Attributes =====

ssize_t vfs_readlink(struct vnode *vn, char *buf, size_t len)
{
    if (vn->type != VNODE_SYMLINK) {
        return -EINVAL;
    }
    mutex_lock(&fs_mutex);
    ssize_t n = vn->ops->read(vn, 0, buf, len, 0);
    mutex_unlock(&fs_mutex);
    return n;
}

void vfs_stat(struct vnode *vn, struct linux_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_dev = vn->dev;
    st->st_ino = vn->ino;
    st->st_mode = vn->mode;
    st->st_nlink = vn->nlink;
    st->st_uid = vn->uid;
    st->st_gid = vn->gid;
    st->st_rdev = vn->rdev;
    st->st_size = (int64_t)vn->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)(align_up(vn->size, 4096UL) / 512);
    st->st_atime = (int64_t)(vn->atime / 1000000000UL);
    st->st_atime_nsec = (int64_t)(vn->atime % 1000000000UL);
    st->st_mtime = (int64_t)(vn->mtime / 1000000000UL);
    st->st_mtime_nsec = (int64_t)(vn->mtime % 1000000000UL);
    st->st_ctime = (int64_t)(vn->ctime / 1000000000UL);
    st->st_ctime_nsec = (int64_t)(vn->ctime % 1000000000UL);
}

void vfs_statfs(struct vnode *vn, struct linux_statfs *st)
{
    memset(st, 0, sizeof(*st));
    st->f_bsize = st->f_frsize = 4096;
    st->f_namelen = VFS_NAME_MAX;
    if (vn->ops->statfs) {
        mutex_lock(&fs_mutex);
        vn->ops->statfs(vn, st);
        mutex_unlock(&fs_mutex);
    }
}

// `times_now` marks an update to the current time, which only needs write permission.
int vfs_setattr(struct vnode *vn, const struct vattr *attr, bool times_now)
{
    const struct proc_group *g = proc_current()->group;
    bool owner = is_owner(vn);
    if (attr->set_mode && !owner) {
        return -EPERM;
    }
    if ((attr->set_atime || attr->set_mtime) && !owner && !(times_now && check_access(vn, W_OK) == 0)) {
        return times_now ? -EACCES : -EPERM;
    }
    if (g->euid != 0 && ((attr->set_uid && attr->uid != vn->uid) ||
                         (attr->set_gid && attr->gid != vn->gid && !(owner && in_group(g, attr->gid, true))) ||
                         ((attr->set_uid || attr->set_gid) && !owner))) {
        return -EPERM;
    }
    mutex_lock(&fs_mutex);
    if (attr->set_mode) {
        vn->mode = (vn->mode & S_IFMT) | (attr->mode & 07777);
        if (g->euid != 0 && !in_group(g, vn->gid, true)) {
            vn->mode &= ~S_ISGID;
        }
    }
    if (attr->set_uid) {
        vn->uid = attr->uid;
    }
    if (attr->set_gid) {
        vn->gid = attr->gid;
    }
    if ((attr->set_uid || attr->set_gid) && vn->type == VNODE_FILE) {
        vn->mode &= ~(S_ISUID | S_ISGID);
    }
    if (attr->set_atime) {
        vn->atime = attr->atime;
    }
    if (attr->set_mtime) {
        vn->mtime = attr->mtime;
    }
    touch(vn, false);
    mutex_unlock(&fs_mutex);
    return 0;
}

int vfs_access(struct vnode *vn, int mode, bool effective_ids)
{
    return check_access_as(vn, mode, effective_ids);
}

int vfs_truncate(struct vnode *vn, size_t new_size)
{
    if (vn->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (vn->type != VNODE_FILE || !vn->ops->truncate) {
        return -EINVAL;
    }
    mutex_lock(&fs_mutex);
    int ret = vn->running ? -ETXTBSY : truncate_file(vn, new_size);
    if (ret == 0) {
        touch(vn, true);
    }
    mutex_unlock(&fs_mutex);
    return ret;
}

// ===== Open files =====

struct file *vfs_file_from_vnode(struct vnode *vn, int flags)
{
    struct file *f = (struct file *)kzalloc(sizeof(struct file));
    f->vnode = vn;
    f->flags = flags & ~(O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC | O_CLOEXEC);
    f->refcount = 1;
    return f;
}

struct file *vfs_dup(struct file *f)
{
    if (f) {
        __atomic_fetch_add(&f->refcount, 1, __ATOMIC_RELAXED);
    }
    return f;
}

struct file *vfs_tryget(struct file *f)
{
    int refs = __atomic_load_n(&f->refcount, __ATOMIC_RELAXED);
    while (refs > 0) {
        if (__atomic_compare_exchange_n(&f->refcount, &refs, refs + 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
            return f;
        }
    }
    return NULL;
}

void vfs_close(struct file *f)
{
    if (!f) {
        return;
    }
    struct vnode *vn = f->vnode;
    void (*unref)(void) = vn->ops ? vn->ops->unref : NULL; // `f` may be gone after the decrement
    if (__atomic_sub_fetch(&f->refcount, 1, __ATOMIC_ACQ_REL) > 0) {
        if (unref) {
            unref();
        }
        return;
    }
    if (__atomic_load_n(&f->epitems, __ATOMIC_ACQUIRE)) {
        epoll_file_closed(f);
    }
    if (vn->locks) {
        lock_release_file(vn, f);
    }
    if (vn->type == VNODE_PIPE && !(f->flags & O_PATH)) {
        pipe_close_end(vn, f->flags);
    } else if (vn->ops && vn->ops->close && !(f->flags & O_PATH)) {
        vn->ops->close(vn);
    }
    vnode_put(vn);
    kfree(f);
}

static int open_mask(int flags)
{
    int acc = flags & O_ACCMODE;
    int mask = acc == O_RDONLY ? R_OK : acc == O_WRONLY ? W_OK : R_OK | W_OK;
    return (flags & O_TRUNC) ? mask | W_OK : mask;
}

// Find or create the file to open. Returns a referenced vnode.
static int open_locked(struct vnode *at, const char *path, int flags, uint32_t mode, struct vnode **out)
{
    struct walk w;
    bool exclusive = (flags & O_CREAT) && (flags & O_EXCL);
    int err = walk_path(at, path, !exclusive && !(flags & O_NOFOLLOW), &w);
    if (err != 0) {
        return err;
    }
    struct vnode *vn = w.vn;
    if (!vn) {
        if (!(flags & O_CREAT)) {
            return -ENOENT;
        }
        if (w.must_be_dir) {
            return -EISDIR;
        }
        err = create_node(&w, S_IFREG | (mode & 07777), NULL, &vn);
        if (err == 0) {
            *out = vnode_get(vn);
        }
        return err;
    }
    if (exclusive) {
        return -EEXIST;
    }
    if (flags & O_PATH) {
        *out = vnode_get(vn);
        return (flags & O_DIRECTORY) && vn->type != VNODE_DIR ? -ENOTDIR : 0;
    }
    if (vn->type == VNODE_SYMLINK) {
        return -ELOOP;
    }
    if ((flags & O_DIRECTORY) && vn->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    if (vn->type == VNODE_DIR && ((flags & O_CREAT) || (open_mask(flags) & W_OK))) {
        return -EISDIR;
    }
    if (vn->type == VNODE_SOCKET) {
        return -ENXIO;
    }
    err = check_access(vn, open_mask(flags));
    if (err == 0 && vn->running && (open_mask(flags) & W_OK)) {
        err = -ETXTBSY;
    }
    if (err == 0 && (flags & O_TRUNC) && vn->type == VNODE_FILE && vn->size > 0) {
        err = truncate_file(vn, 0);
        if (err == 0) {
            touch(vn, true);
        }
    }
    if (err == 0) {
        *out = vnode_get(vn);
    }
    return err;
}

// Remember the absolute path of a regular file the first time it is opened under its own name,
// not through a symbolic link.
static void note_path_locked(struct vnode *vn, struct vnode *at, const char *path)
{
    if (vn->type != VNODE_FILE || vn->path || vn->dev == DEV_PROC) { // procfs recycles its nodes
        return;
    }
    struct walk w;
    if (walk_path(at, path, false, &w) != 0 || w.vn != vn) {
        return;
    }
    char *buf = (char *)kmalloc(VFS_PATH_MAX + VFS_NAME_MAX + 2);
    int len = vfs_dir_path_locked(w.dir, buf, VFS_PATH_MAX);
    if (len > 0) {
        size_t end = (size_t)len - 1;
        if (end > 1) {
            buf[end++] = '/';
        }
        size_t n = str_len(w.last) + 1;
        memcpy(buf + end, w.last, n);
        vn->path = (char *)kmalloc(end + n);
        memcpy(vn->path, buf, end + n);
    }
    kfree(buf);
}

int vfs_openat(struct vnode *at, const char *path, int flags, uint32_t mode, struct file **out)
{
    struct vnode *vn = NULL;
    mutex_lock(&fs_mutex);
    int err = open_locked(at, path, flags, mode, &vn);
    if (err == 0) {
        note_path_locked(vn, at, path);
    }
    mutex_unlock(&fs_mutex);
    if (err != 0) {
        return err;
    }

    if (vn->type == VNODE_FD && !(flags & O_PATH)) {
        struct file *f = proc_fd_ref((int)vn->rdev);
        vnode_put(vn);
        if (!f) {
            return -ENOENT;
        }
        int have = f->flags & O_ACCMODE;
        if (have != O_RDWR && have != (flags & O_ACCMODE)) {
            vfs_close(f);
            return -EACCES;
        }
        *out = f;
        return 0;
    }
    if (vn->type == VNODE_PIPE && !(flags & O_PATH)) {
        err = pipe_open_fifo(vn, flags);
        if (err != 0) {
            vnode_put(vn);
            return err;
        }
    }
    if (vn->ops->open && !(flags & O_PATH)) {
        err = vn->ops->open(&vn, flags);
        if (err != 0) {
            vnode_put(vn);
            return err;
        }
    }
    *out = vfs_file_from_vnode(vn, flags);
    return 0;
}

// Files whose I/O runs under fs_mutex. /proc/PID/mem is not one: reading another process's
// memory may fault in pages of its files, which takes fs_mutex itself.
static bool is_fs_vnode(const struct vnode *vn)
{
    return (vn->type == VNODE_FILE || vn->type == VNODE_DIR) && !(vn->dev == DEV_PROC && procfs_is_mem(vn));
}

ssize_t vfs_pread(struct file *f, void *buf, size_t len, size_t offset)
{
    struct vnode *vn = f->vnode;
    if ((f->flags & O_ACCMODE) == O_WRONLY || (f->flags & O_PATH)) {
        return -EBADF;
    }
    if (vn->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (vn->type == VNODE_PIPE) {
        return pipe_read(vn, 0, buf, len, f->flags);
    }
    if (!vn->ops->read) {
        return -EINVAL;
    }
    if (!is_fs_vnode(vn)) {
        return vn->ops->read(vn, offset, buf, len, f->flags);
    }
    mutex_lock(&fs_mutex);
    ssize_t n = vn->ops->read(vn, offset, buf, len, f->flags);
    if (n > 0) {
        cache_overlay(vn, offset, (uint8_t *)buf, (size_t)n, false);
    }
    // Like Linux's relatime: record only the first access after a modification.
    if (n > 0 && vn->atime <= vn->mtime) {
        vn->atime = realtime_ns();
        sync_vnode(vn);
    }
    mutex_unlock(&fs_mutex);
    return n;
}

static ssize_t write_at(struct file *f, const void *buf, size_t len, size_t *offset, bool append)
{
    struct vnode *vn = f->vnode;
    if ((f->flags & O_ACCMODE) == O_RDONLY || (f->flags & O_PATH)) {
        return -EBADF;
    }
    if (vn->type == VNODE_PIPE) {
        return pipe_write(vn, 0, buf, len, f->flags);
    }
    if (!vn->ops->write) {
        return -EINVAL;
    }
    if (!is_fs_vnode(vn)) {
        return vn->ops->write(vn, *offset, buf, len, f->flags);
    }
    mutex_lock(&fs_mutex);
    if (append) {
        *offset = vn->size;
    }
    ssize_t n = vn->ops->write(vn, *offset, buf, len, f->flags);
    if (n > 0) {
        cache_overlay(vn, *offset, (uint8_t *)(uintptr_t)buf, (size_t)n, true);
        *offset += (size_t)n;
        if (proc_current()->group->euid != 0) {
            vn->mode &= ~(S_ISUID | S_ISGID);
        }
        touch(vn, true);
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
    if (!is_fs_vnode(f->vnode)) {
        return -ESPIPE;
    }
    int64_t base;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = (int64_t)f->offset;
        break;
    case SEEK_END:
        base = (int64_t)f->vnode->size;
        break;
    default:
        return -EINVAL;
    }
    int64_t pos;
    if (__builtin_add_overflow(base, offset, &pos)) {
        return -EOVERFLOW;
    }
    if (pos < 0) {
        return -EINVAL;
    }
    f->offset = (size_t)pos;
    return pos;
}

bool vfs_emit_dirent(void *buf, size_t len, size_t *used, uint64_t ino, int64_t next_offset,
                     uint32_t mode, const char *name, size_t name_len)
{
    size_t reclen = align_up(offsetof(struct linux_dirent64, d_name) + name_len + 1, 8);
    if (*used + reclen > len) {
        return false;
    }
    struct linux_dirent64 *de = (struct linux_dirent64 *)(void *)((uint8_t *)buf + *used);
    memset(de, 0, reclen);
    de->d_ino = ino;
    de->d_off = next_offset;
    de->d_reclen = (uint16_t)reclen;
    de->d_type = (uint8_t)((mode & S_IFMT) >> 12);
    memcpy(de->d_name, name, name_len);
    *used += reclen;
    return true;
}

ssize_t vfs_getdents64(struct file *f, void *buf, size_t len)
{
    struct vnode *vn = f->vnode;
    if (vn->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    if (f->flags & O_PATH) {
        return -EBADF;
    }
    mutex_lock(&fs_mutex);
    ssize_t n = vn->nlink == 0 ? 0 : vn->ops->getdents64(vn, &f->offset, buf, len);
    mutex_unlock(&fs_mutex);
    return n;
}

short vfs_poll_events(struct file *f, short events)
{
    const struct vnode_ops *ops = f->vnode->ops;
    if (f->flags & O_PATH) {
        return POLLNVAL;
    }
    if (f->vnode->type == VNODE_PIPE) { // A named FIFO has the operations of its file system
        return pipe_poll(f->vnode, f->flags, events);
    }
    if (ops && ops->poll) {
        return ops->poll(f->vnode, f->flags, events);
    }
    return (short)(events & (POLLIN | POLLOUT)); // Files and directories never block
}

// ===== Loading executables =====

int vfs_open_program(const char *path, uint8_t *header, size_t *header_len, struct vnode **out_vn,
                     char **out_path)
{
    struct walk w;
    mutex_lock(&fs_mutex);
    int err = walk_path(NULL, path, true, &w);
    if (err == 0 && !w.vn) {
        err = -ENOENT;
    }
    if (err != 0) {
        mutex_unlock(&fs_mutex);
        return err;
    }
    struct vnode *vn = vnode_get(w.vn);
    char *full = (char *)kmalloc(VFS_PATH_MAX + VFS_NAME_MAX + 2);
    int len = vfs_dir_path_locked(w.dir, full, VFS_PATH_MAX);
    if (len <= 0) {
        full[0] = '\0';
    } else {
        size_t end = (size_t)len - 1;
        if (end > 1) {
            full[end++] = '/';
        }
        memcpy(full + end, w.last, str_len(w.last) + 1);
    }
    struct walk direct;
    bool named = walk_path(NULL, path, false, &direct) == 0 && direct.vn == vn; // Not via a symlink
    if (named && full[0] && vn->type == VNODE_FILE && !vn->path && vn->dev != DEV_PROC) {
        size_t n = str_len(full) + 1;
        vn->path = (char *)kmalloc(n);
        memcpy(vn->path, full, n);
    }
    mutex_unlock(&fs_mutex);
    err = vn->type != VNODE_FILE ? -EACCES : check_access(vn, X_OK);
    if (err == 0) {
        mutex_lock(&fs_mutex);
        ssize_t n = vn->ops->read(vn, 0, header, PAGE_SIZE, 0);
        mutex_unlock(&fs_mutex);
        *header_len = n > 0 ? (size_t)n : 0;
        err = n < 0 ? (int)n : n == 0 ? -ENOEXEC : 0;
    }
    if (err != 0) {
        kfree(full);
        vnode_put(vn);
        return err;
    }
    *out_vn = vn;
    *out_path = full;
    return 0;
}
