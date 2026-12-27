// FILE: kernel/fs/devfs.c
// Device nodes, /dev/fd, and the kernel random number source

#include "kcov.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "random.h"
#include "smp.h"
#include "syscall.h"
#include "tty.h"
#include "udrv.h"
#include "vfs.h"
#include "virtio_mmio.h"
#include "trace.h"

static ssize_t null_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)buf;
    (void)len;
    (void)flags;
    return 0;
}

static ssize_t null_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)buf;
    (void)flags;
    return (ssize_t)len;
}

static ssize_t zero_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)flags;
    memset(buf, 0, len);
    return (ssize_t)len;
}

static ssize_t full_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)buf;
    (void)len;
    (void)flags;
    return -ENOSPC;
}

static ssize_t random_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)flags;
    random_bytes(buf, len);
    return (ssize_t)len;
}

static ssize_t random_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)flags;
    random_mix(buf, len);
    return (ssize_t)len;
}

static const struct vnode_ops null_ops = {.read = null_read, .write = null_write};
static const struct vnode_ops zero_ops = {.read = zero_read, .write = null_write};
static const struct vnode_ops full_ops = {.read = zero_read, .write = full_write};
static const struct vnode_ops random_ops = {.read = random_read, .write = random_write};

// ===== /dev/fd =====

// Nodes are created on first use and never freed, so a lookup can hand them out unreferenced.
static struct vnode *fd_nodes[PROC_MAX_FDS];
static struct spinlock fd_nodes_lock = SPINLOCK_INIT("devfs_fd");

// Opening one opens the descriptor it names (VNODE_FD); the node itself does nothing, but has
// operations, since the VFS calls them unchecked (utimensat with AT_SYMLINK_NOFOLLOW syncs it).
static const struct vnode_ops fd_node_ops = {0};

static struct vnode *fd_node(int fd)
{
    spin_lock(&fd_nodes_lock);
    struct vnode *vn = fd_nodes[fd];
    if (!vn && (vn = kzalloc(sizeof(*vn))) != NULL) {
        vnode_init(vn, S_IFCHR | 0666);
        vn->type = VNODE_FD;
        vn->dev = DEV_DEVFS;
        vn->ino = 1000 + (uint64_t)fd;
        vn->rdev = (uint64_t)fd;
        vn->nlink = 1;
        vn->ops = &fd_node_ops;
        fd_nodes[fd] = vn;
    }
    spin_unlock(&fd_nodes_lock);
    return vn;
}

static struct vnode *fd_lookup(struct vnode *dir, const char *name)
{
    (void)dir;
    int fd = 0;
    const char *p = name;
    while (*p >= '0' && *p <= '9' && fd < PROC_MAX_FDS) {
        fd = fd * 10 + (*p++ - '0');
    }
    if (*p || p == name || (name[0] == '0' && name[1]) || fd >= PROC_MAX_FDS ||
        !proc_fd_is_open(fd)) {
        return NULL;
    }
    return fd_node(fd);
}

static ssize_t fd_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    (void)dir;
    size_t used = 0;
    for (; *offset < PROC_MAX_FDS; (*offset)++) {
        int fd = (int)*offset;
        if (!proc_fd_is_open(fd)) {
            continue;
        }
        char name[8];
        size_t n = 0;
        for (int div = 1000; div > 1; div /= 10) {
            if (fd >= div) {
                name[n++] = (char)('0' + fd / div % 10);
            }
        }
        name[n++] = (char)('0' + fd % 10);
        if (!vfs_emit_dirent(buf, len, &used, 1000 + (uint64_t)fd, fd + 1, S_IFCHR, name, n)) {
            break;
        }
    }
    return (ssize_t)used;
}

static const struct vnode_ops fd_dir_ops = {.lookup = fd_lookup, .getdents64 = fd_getdents64};

// ===== Tree =====

static void add_node(struct vnode *dir, const char *name, struct vnode *vn, const struct vnode_ops *ops)
{
    vn->ops = ops;
    vn->dev = DEV_DEVFS;
    vn->nlink = 1;
    dir->ops->add(dir, name, vn);
}

// Character devices by number, for device nodes that mknod() makes elsewhere. The first devfs
// fills it; later instances (mount -t devtmpfs) find their numbers there already.
#define REGISTRY_MAX 32
static struct spinlock registry_lock = SPINLOCK_INIT("devfs_reg");
static struct vnode *registry[REGISTRY_MAX];

static void register_device(struct vnode *vn)
{
    spin_lock(&registry_lock);
    for (size_t i = 0; i < REGISTRY_MAX; i++) {
        if (registry[i] && registry[i]->rdev == vn->rdev) {
            spin_unlock(&registry_lock);
            return;
        }
        if (!registry[i]) {
            registry[i] = vnode_get(vn);
            spin_unlock(&registry_lock);
            return;
        }
    }
    spin_unlock(&registry_lock);
}

struct vnode *devfs_find(uint32_t type, uint64_t rdev)
{
    if (type != S_IFCHR) {
        return NULL; // vOS has no block device nodes yet
    }
    struct vnode *found = NULL;
    spin_lock(&registry_lock);
    for (size_t i = 0; i < REGISTRY_MAX && registry[i]; i++) {
        if (registry[i]->rdev == rdev) {
            found = vnode_get(registry[i]);
            break;
        }
    }
    spin_unlock(&registry_lock);
    return found;
}

static struct vnode *add_device(struct vnode *dir, const char *name, uint64_t rdev, uint32_t perm,
                               const struct vnode_ops *ops)
{
    struct vnode *vn = dir->ops->alloc(dir, S_IFCHR | perm);
    vn->rdev = rdev;
    add_node(dir, name, vn, ops);
    register_device(vn);
    return vn;
}

static void add_symlink(struct vnode *dir, const char *name, const char *target, size_t len)
{
    struct vnode *vn = dir->ops->alloc(dir, S_IFLNK | 0777);
    vn->nlink = 1;
    vn->ops->write(vn, 0, target, len, 0);
    dir->ops->add(dir, name, vn);
}

#define MKDEV(major, minor) (((uint64_t)(major) << 8) | (minor))

struct vnode *devfs_create_root(void)
{
    struct vnode *root = tmpfs_create_root(0755);
    add_device(root, "null", MKDEV(1, 3), 0666, &null_ops);
    add_device(root, "zero", DEV_ZERO_RDEV, 0666, &zero_ops);
    add_device(root, "full", MKDEV(1, 7), 0666, &full_ops);
    add_device(root, "random", MKDEV(1, 8), 0666, &random_ops);
    add_device(root, "urandom", MKDEV(1, 9), 0666, &random_ops);
    add_device(root, "kcov", MKDEV(10, 241), 0666, kcov_dev_ops());
    add_device(root, "tty", MKDEV(5, 0), 0666, &ctty_ops);
    add_device(root, "ptmx", MKDEV(5, 2), 0666, &ptmx_ops);
    add_device(root, "trace", MKDEV(10, 240), 0600, trace_dev_ops()); // Kernel tracepoints (root)

    struct vnode *console = tty_console_node();
    console->ino = 900;
    console->rdev = MKDEV(5, 1);
    add_node(root, "console", console, &tty_ops);
    register_device(console);

    struct vnode *pts_dir = root->ops->alloc(root, S_IFDIR | 0755);
    add_node(root, "pts", pts_dir, &pts_dir_ops);

    struct vnode *fd_dir = root->ops->alloc(root, S_IFDIR | 0555);
    add_node(root, "fd", fd_dir, &fd_dir_ops);
    add_symlink(root, "stdin", "/dev/fd/0", 9);
    add_symlink(root, "stdout", "/dev/fd/1", 9);
    add_symlink(root, "stderr", "/dev/fd/2", 9);

    // Graphics and input, owned by the video and input groups as on Linux
    static bool first = true;
    if (virtio_gpu_present()) {
        struct vnode *fb = add_device(root, "fb0", MKDEV(29, 0), 0660, virtio_gpu_fb_ops());
        fb->gid = 44;
        if (first) {
            virtio_gpu_set_node(fb);
        }
    }
    if (virtio_gpu_has_3d()) {
        struct vnode *gpu3d = add_device(root, "vosgpu", MKDEV(226, 128), 0666, virtio_gpu_3d_ops());
        gpu3d->gid = 44;
    }
    if (virtio_input_count() > 0) {
        struct vnode *input = root->ops->alloc(root, S_IFDIR | 0755);
        input->nlink = 2;
        root->ops->add(root, "input", input);
        for (int i = 0; i < virtio_input_count(); i++) {
            char name[8] = "event0";
            name[5] = (char)('0' + i);
            struct vnode *ev = add_device(input, name, MKDEV(13, 64 + i), 0660, virtio_input_ops());
            ev->gid = 105;
        }
    }
    // Devices for user-space drivers (docs/drivers.md): root only, one driver at a time
    if (udrv_count() > 0) {
        struct vnode *drv = root->ops->alloc(root, S_IFDIR | 0755);
        drv->nlink = 2;
        root->ops->add(root, "drv", drv);
        for (int i = 0; i < udrv_count(); i++) {
            add_device(drv, udrv_name(i), MKDEV(240, i), 0600, udrv_ops());
        }
    }
    if (virtio_snd_present()) {
        struct vnode *dsp = add_device(root, "dsp", MKDEV(14, 3), 0666, virtio_snd_dsp_ops());
        dsp->gid = 0;
        struct vnode *mixer = add_device(root, "mixer", MKDEV(14, 0), 0666, virtio_snd_mixer_ops());
        mixer->gid = 0;
    }
    first = false;

    struct vnode *shm = root->ops->alloc(root, S_IFDIR | S_ISVTX | 0777);
    shm->nlink = 2;
    root->ops->add(root, "shm", shm);
    return root;
}
