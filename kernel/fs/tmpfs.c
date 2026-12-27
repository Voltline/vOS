// FILE: kernel/fs/tmpfs.c
// In-memory file system storing file contents in individually allocated pages

#include "kernel.h"
#include "mm.h"
#include "syscall.h"
#include "vfs.h"

// Leave this much memory to the rest of the system.
#define TMPFS_RESERVE_PAGES 4096UL

struct tmpfs_entry {
    struct tmpfs_entry *next;
    size_t cookie; // Position for getdents64; stable while other entries come and go
    struct vnode *vnode;
    size_t name_len;
    char name[];
};

struct tmpfs_node {
    struct tmpfs_entry *children; // Directories: ordered by cookie
    struct tmpfs_entry *children_tail;
    size_t next_cookie;
    uint8_t **pages; // Files and symlinks: NULL entries are holes
    size_t page_slots;
};

static const struct vnode_ops tmpfs_file_ops;
static const struct vnode_ops tmpfs_dir_ops;
static uint64_t next_ino = 1;
static size_t tmpfs_pages_used = 0;

size_t tmpfs_used_pages(void)
{
    return __atomic_load_n(&tmpfs_pages_used, __ATOMIC_RELAXED);
}

static size_t name_length(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static struct tmpfs_node *node_of(const struct vnode *vn)
{
    return (struct tmpfs_node *)vn->priv;
}

static struct vnode *tmpfs_alloc(struct vnode *dir, uint32_t mode)
{
    static uint32_t next_fsid = 0x20; // Above the DEV_* numbers
    struct vnode *vn = (struct vnode *)kzalloc(sizeof(struct vnode));
    if (!vn) {
        return NULL;
    }
    void *priv = kzalloc(sizeof(struct tmpfs_node));
    if (!priv) {
        kfree(vn);
        return NULL;
    }
    vnode_init(vn, mode);
    vn->dev = DEV_TMPFS;
    vn->fsid = dir ? dir->fsid : __atomic_fetch_add(&next_fsid, 1, __ATOMIC_RELAXED); // A root starts one
    vn->ino = __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    vn->priv = priv;
    vn->ops = vn->type == VNODE_DIR ? &tmpfs_dir_ops : &tmpfs_file_ops;
    return vn;
}

struct vnode *tmpfs_create_root(uint32_t mode)
{
    struct vnode *vn = tmpfs_alloc(NULL, S_IFDIR | mode);
    if (vn) {
        vn->nlink = 2;
    }
    return vn;
}

struct vnode *tmpfs_create_anonymous(size_t size)
{
    struct vnode *vn = tmpfs_alloc(NULL, S_IFREG | 0600);
    if (vn) {
        vn->size = size;
    }
    return vn;
}

static void free_pages_from(struct tmpfs_node *tn, size_t first)
{
    for (size_t i = first; i < tn->page_slots; i++) {
        if (tn->pages[i]) {
            free_page((paddr_t)(uintptr_t)tn->pages[i]);
            tn->pages[i] = NULL;
            __atomic_sub_fetch(&tmpfs_pages_used, 1, __ATOMIC_RELAXED);
        }
    }
}

static void tmpfs_release(struct vnode *vn)
{
    struct tmpfs_node *tn = node_of(vn);
    free_pages_from(tn, 0);
    kfree(tn->pages);
    kfree(tn);
    kfree(vn);
}

static ssize_t tmpfs_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
    if (offset >= vn->size) {
        return 0;
    }
    if (len > vn->size - offset) {
        len = vn->size - offset;
    }
    struct tmpfs_node *tn = node_of(vn);
    for (size_t done = 0; done < len;) {
        size_t idx = (offset + done) / PAGE_SIZE;
        size_t off = (offset + done) % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - off < len - done ? PAGE_SIZE - off : len - done;
        if (idx < tn->page_slots && tn->pages[idx]) {
            memcpy((uint8_t *)buf + done, tn->pages[idx] + off, chunk);
        } else {
            memset((uint8_t *)buf + done, 0, chunk);
        }
        done += chunk;
    }
    return (ssize_t)len;
}

static bool reserve_slots(struct tmpfs_node *tn, size_t slots)
{
    if (slots <= tn->page_slots) {
        return true;
    }
    size_t max_pages = pmm_total_pages();
    if (slots > max_pages) {
        return false;
    }
    size_t max_sz = ~(size_t)0;
    size_t cap = tn->page_slots ? tn->page_slots : 4;
    while (cap < slots) {
        if (cap > max_sz / 2) {
            cap = slots;
            break;
        }
        cap *= 2;
    }
    if (cap > max_sz / sizeof(uint8_t *)) {
        return false;
    }
    uint8_t **pages = (uint8_t **)kzalloc(cap * sizeof(uint8_t *));
    if (!pages) {
        return false;
    }
    if (tn->pages) {
        memcpy(pages, tn->pages, tn->page_slots * sizeof(uint8_t *));
        kfree(tn->pages);
    }
    tn->pages = pages;
    tn->page_slots = cap;
    return true;
}

static bool populate_page(struct tmpfs_node *tn, size_t idx)
{
    if (!tn->pages[idx]) {
        if (pmm_free_pages() < TMPFS_RESERVE_PAGES) {
            return false;
        }
        tn->pages[idx] = (uint8_t *)(uintptr_t)alloc_pages_try(1);
        if (tn->pages[idx]) {
            __atomic_fetch_add(&tmpfs_pages_used, 1, __ATOMIC_RELAXED);
        }
    }
    return tn->pages[idx] != NULL;
}

// Mappings use the file's own pages, so they always agree with read() and write().
static int tmpfs_get_page(struct vnode *vn, size_t index, paddr_t *out)
{
    struct tmpfs_node *tn = node_of(vn);
    if (index >= pmm_total_pages() || !reserve_slots(tn, index + 1)) {
        return -ENOMEM;
    }
    if (!populate_page(tn, index)) {
        return -ENOMEM;
    }
    *out = (paddr_t)(uintptr_t)tn->pages[index];
    page_get(*out);
    return 0;
}

static ssize_t tmpfs_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)flags;
    struct tmpfs_node *tn = node_of(vn);
    if (offset + len < offset || (offset + len) / PAGE_SIZE > pmm_total_pages()) {
        return -EFBIG;
    }
    if ((vn->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) ||
        ((vn->seals & F_SEAL_GROW) && offset + len > vn->size)) {
        return -EPERM;
    }
    if (!reserve_slots(tn, align_up(offset + len, PAGE_SIZE) / PAGE_SIZE)) {
        return -ENOMEM;
    }
    size_t done = 0;
    while (done < len) {
        size_t idx = (offset + done) / PAGE_SIZE;
        size_t off = (offset + done) % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - off < len - done ? PAGE_SIZE - off : len - done;
        if (!populate_page(tn, idx)) {
            break;
        }
        memcpy(tn->pages[idx] + off, (const uint8_t *)buf + done, chunk);
        done += chunk;
    }
    if (offset + done > vn->size) {
        vn->size = offset + done;
    }
    return done > 0 || len == 0 ? (ssize_t)done : -ENOSPC;
}

static int tmpfs_truncate(struct vnode *vn, size_t new_size)
{
    struct tmpfs_node *tn = node_of(vn);
    if (((vn->seals & F_SEAL_SHRINK) && new_size < vn->size) ||
        ((vn->seals & F_SEAL_GROW) && new_size > vn->size)) {
        return -EPERM;
    }
    if (new_size < vn->size) {
        size_t idx = new_size / PAGE_SIZE;
        size_t off = new_size % PAGE_SIZE;
        if (off && idx < tn->page_slots && tn->pages[idx]) {
            memset(tn->pages[idx] + off, 0, PAGE_SIZE - off);
        }
        free_pages_from(tn, align_up(new_size, PAGE_SIZE) / PAGE_SIZE);
        if (new_size == 0) {
            kfree(tn->pages);
            tn->pages = NULL;
            tn->page_slots = 0;
        }
    }
    vn->size = new_size;
    return 0;
}

// Link that points at the entry named `name`, or at the NULL terminator.
static struct tmpfs_entry **find_entry(struct vnode *dir, const char *name, struct tmpfs_entry **out_prev)
{
    size_t len = name_length(name);
    struct tmpfs_entry *prev = NULL;
    struct tmpfs_entry **pp = &node_of(dir)->children;
    while (*pp && ((*pp)->name_len != len || strcmp((*pp)->name, name) != 0)) {
        prev = *pp;
        pp = &(*pp)->next;
    }
    if (out_prev) {
        *out_prev = prev;
    }
    return pp;
}

static struct vnode *tmpfs_lookup(struct vnode *dir, const char *name)
{
    struct tmpfs_entry *e = *find_entry(dir, name, NULL);
    return e ? e->vnode : NULL;
}

static int tmpfs_add(struct vnode *dir, const char *name, struct vnode *vn)
{
    size_t len = name_length(name);
    struct tmpfs_entry *e = (struct tmpfs_entry *)kzalloc(sizeof(*e) + len + 1);
    if (!e) {
        return -ENOMEM;
    }
    struct tmpfs_node *tn = node_of(dir);
    memcpy(e->name, name, len + 1);
    e->name_len = len;
    e->vnode = vn;
    e->cookie = ++tn->next_cookie;
    e->next = NULL;
    if (tn->children_tail) {
        tn->children_tail->next = e;
    } else {
        tn->children = e;
    }
    tn->children_tail = e;
    dir->size += sizeof(*e);
    return 0;
}

static int tmpfs_remove(struct vnode *dir, const char *name)
{
    struct tmpfs_entry *prev = NULL;
    struct tmpfs_entry **pp = find_entry(dir, name, &prev);
    struct tmpfs_entry *e = *pp;
    if (!e) {
        return -ENOENT;
    }
    struct tmpfs_node *tn = node_of(dir);
    *pp = e->next;
    if (tn->children_tail == e) {
        tn->children_tail = prev;
    }
    kfree(e);
    dir->size -= sizeof(*e);
    return 0;
}

static int tmpfs_replace(struct vnode *dir, const char *name, struct vnode *vn)
{
    struct tmpfs_entry *e = *find_entry(dir, name, NULL);
    if (!e) {
        return -ENOENT;
    }
    e->vnode = vn;
    return 0;
}

static bool tmpfs_is_empty(struct vnode *dir)
{
    return node_of(dir)->children == NULL;
}

static bool tmpfs_name_of(struct vnode *dir, const struct vnode *child, char name[VFS_NAME_MAX + 1])
{
    for (struct tmpfs_entry *e = node_of(dir)->children; e; e = e->next) {
        if (e->vnode == child) {
            memcpy(name, e->name, e->name_len + 1);
            return true;
        }
    }
    return false;
}

static ssize_t tmpfs_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    size_t used = 0;
    for (struct tmpfs_entry *e = node_of(dir)->children; e; e = e->next) {
        if (e->cookie <= *offset) {
            continue;
        }
        if (!vfs_emit_dirent(buf, len, &used, e->vnode->ino, (int64_t)e->cookie, e->vnode->mode,
                             e->name, e->name_len)) {
            return used > 0 ? (ssize_t)used : -EINVAL;
        }
        *offset = e->cookie;
    }
    return (ssize_t)used;
}

// Something besides the tree refers to a node below `dir`: an open file, a working
// directory, or a mapping.
static bool busy_below(struct vnode *dir)
{
    for (struct tmpfs_entry *e = node_of(dir)->children; e; e = e->next) {
        struct vnode *vn = e->vnode;
        if (__atomic_load_n(&vn->refcount, __ATOMIC_RELAXED) > 1 || vn->mounted ||
            (vn->type == VNODE_DIR && busy_below(vn))) {
            return true;
        }
    }
    return false;
}

bool tmpfs_busy(struct vnode *root)
{
    return busy_below(root);
}

// Free every node of an unmounted tree, like unlinking all of it.
static void destroy_dir(struct vnode *dir)
{
    struct tmpfs_entry *e = node_of(dir)->children;
    node_of(dir)->children = NULL;
    node_of(dir)->children_tail = NULL;
    while (e) {
        struct tmpfs_entry *next = e->next;
        struct vnode *vn = e->vnode;
        if (vn->type == VNODE_DIR) {
            destroy_dir(vn);
            vn->nlink = 0;
            vnode_put(vn);
        } else if (--vn->nlink == 0) {
            vnode_put(vn);
        }
        kfree(e);
        e = next;
    }
}

void tmpfs_destroy(struct vnode *root)
{
    destroy_dir(root);
    root->nlink = 0;
    vnode_put(root);
}

static void tmpfs_statfs(struct vnode *vn, struct linux_statfs *st)
{
    (void)vn;
    size_t avail = pmm_free_pages();
    st->f_type = 0x01021994;
    st->f_blocks = pmm_total_pages();
    st->f_bfree = st->f_bavail = avail > TMPFS_RESERVE_PAGES ? avail - TMPFS_RESERVE_PAGES : 0;
}

static const struct vnode_ops tmpfs_file_ops = {
    .read = tmpfs_read,
    .write = tmpfs_write,
    .truncate = tmpfs_truncate,
    .get_page = tmpfs_get_page,
    .statfs = tmpfs_statfs,
    .release = tmpfs_release,
};

static const struct vnode_ops tmpfs_dir_ops = {
    .lookup = tmpfs_lookup,
    .alloc = tmpfs_alloc,
    .add = tmpfs_add,
    .remove = tmpfs_remove,
    .replace = tmpfs_replace,
    .is_empty = tmpfs_is_empty,
    .name_of = tmpfs_name_of,
    .getdents64 = tmpfs_getdents64,
    .statfs = tmpfs_statfs,
    .release = tmpfs_release,
};
