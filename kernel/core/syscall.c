// FILE: kernel/syscall.c
// The Linux-compatible system call dispatcher

#include "blk.h"
#include "epoll.h"
#include "io_uring.h"
#include "port.h"
#include "syscall.h"
#include "smp.h"
#include "kernel.h"
#include "mm.h"
#include "swap.h"
#include "workqueue.h"
#include "proc.h"
#include "random.h"
#include "socket.h"
#include "trap.h"
#include "tty.h"
#include "vfs.h"
#include "trace.h"

#define SYS_IO_BUF_MAX 4096
// read() and write() bounce data through a kernel buffer: small transfers (a pipe's byte, a
// terminal line) use one on the stack instead of the heap, and regular files take up to
// SYS_FILE_IO_BUF_MAX per call into the file system instead of 4 KiB.
#define SYS_IO_SMALL 256
#define SYS_FILE_IO_BUF_MAX (64 * 1024)
#define MAX_RW_COUNT_SYS 0x7ffff000UL // Most one read or write transfers, as on Linux

// ===== Files and directories =====

static inline bool in_cap_mode(void)
{
    const struct process *p = proc_current();
    return p && p->group && p->group->cap_mode;
}

static struct file *cap_fd_get(struct process *p, int fd, uint64_t need, int *err_out)
{
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        if (err_out) *err_out = -EBADF;
        return NULL;
    }
    uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
    if ((rights & need) != need) {
        if (err_out) *err_out = -ENOTCAPABLE;
        return NULL;
    }
    if (err_out) *err_out = 0;
    return f;
}

static long sys_cap_enter(void)
{
    struct process *p = proc_current();
    if (!p || !p->group) {
        return -EINVAL;
    }
    __atomic_store_n(&p->group->cap_mode, true, __ATOMIC_RELEASE);
    return 0;
}

static long sys_cap_getmode(vaddr_t mode_va)
{
    unsigned int mode = in_cap_mode() ? 1U : 0U;
    return copy_to_user(proc_current()->root_pt, mode_va, &mode, sizeof(mode)) ? 0 : -EFAULT;
}

static long sys_cap_rights_limit(int fd, uint64_t rights)
{
    if (rights & ~CAP_ALL) {
        return -EINVAL;
    }
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    for (;;) {
        uint64_t cur = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
        if (rights & ~cur) {
            return -ENOTCAPABLE;
        }
        if (__atomic_compare_exchange_n(&f->rights, &cur, rights, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
    }
}

static long sys_cap_rights_get(int fd, vaddr_t rights_va)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
    return copy_to_user(proc_current()->root_pt, rights_va, &rights, sizeof(rights)) ? 0 : -EFAULT;
}

// Copy a path from user space into a new kernel buffer, which the caller frees.
static int get_path(vaddr_t va, char **out)
{
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    if (!path) {
        return -ENOMEM;
    }
    ssize_t n = copy_strn_from_user(proc_current()->root_pt, path, va, VFS_PATH_MAX);
    if (n < 0) {
        kfree(path);
        return (int)n;
    }
    *out = path;
    return 0;
}

// Resolve the directory argument of an *at() call. Absolute paths ignore it outside cap mode.
static int get_dir_cap(int dirfd, const char *path, uint64_t need_rights,
                       struct vnode **out, uint64_t *dir_rights_out)
{
    *out = NULL;
    if (dir_rights_out) {
        *dir_rights_out = CAP_ALL;
    }
    if (in_cap_mode() && (dirfd == AT_FDCWD || path[0] == '/')) {
        return -ECAPMODE;
    }
    if (dirfd == AT_FDCWD || path[0] == '/') {
        return 0;
    }
    struct file *f = proc_fd_get(proc_current(), dirfd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type != VNODE_DIR) {
        return -ENOTDIR;
    }
    uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
    if ((rights & need_rights) != need_rights) {
        return -ENOTCAPABLE;
    }
    *out = f->vnode;
    if (dir_rights_out) {
        *dir_rights_out = rights;
    }
    return 0;
}

static int get_path_at_cap(int dirfd, vaddr_t va, uint64_t need_rights,
                           char **path, struct vnode **dir, uint64_t *dir_rights_out)
{
    int err = get_path(va, path);
    if (err == 0 && (err = get_dir_cap(dirfd, *path, need_rights, dir, dir_rights_out)) != 0) {
        kfree(*path);
    }
    return err;
}

// Look up the vnode an *at() call refers to; the caller drops the reference. With AT_EMPTY_PATH
// an empty path (or a NULL one, for utimensat) means `dirfd` itself.
static int get_vnode_at_cap(int dirfd, vaddr_t va, int flags,
                            uint64_t fd_rights, uint64_t lookup_rights, struct vnode **out)
{
    char *path = NULL;
    int err = va ? get_path(va, &path) : 0;
    if (err != 0) {
        return err;
    }
    if (!path || (path[0] == '\0' && (flags & AT_EMPTY_PATH))) {
        struct file *f = proc_fd_get(proc_current(), dirfd);
        if (f) {
            uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
            if ((rights & fd_rights) != fd_rights) {
                err = -ENOTCAPABLE;
            } else {
                *out = vnode_get(f->vnode);
            }
        } else if (dirfd == AT_FDCWD) {
            if (in_cap_mode()) {
                err = -ECAPMODE;
            } else {
                err = vfs_lookupat(NULL, ".", true, out);
            }
        } else {
            err = -EBADF;
        }
    } else {
        struct vnode *dir = NULL;
        err = get_dir_cap(dirfd, path, lookup_rights, &dir, NULL);
        if (err == 0) {
            err = vfs_lookupat(dir, path, !(flags & AT_SYMLINK_NOFOLLOW), out);
        }
    }
    kfree(path);
    if (err == 0 && (*out)->type == VNODE_FD && !(flags & AT_SYMLINK_NOFOLLOW)) {
        if (in_cap_mode()) {
            vnode_put(*out);
            return -ECAPMODE;
        }
        struct file *f = proc_fd_get(proc_current(), (int)(*out)->rdev);
        vnode_put(*out);
        if (!f) {
            return -ENOENT;
        }
        *out = vnode_get(f->vnode);
    }
    return err;
}

static int get_vnode_at(int dirfd, vaddr_t va, int flags, struct vnode **out)
{
    return get_vnode_at_cap(dirfd, va, flags, CAP_FSTAT, CAP_LOOKUP, out);
}

static long sys_getcwd(vaddr_t buf_va, size_t size)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    char *buf = (char *)kmalloc(VFS_PATH_MAX);
    long ret = vfs_getcwd(buf, size < VFS_PATH_MAX ? size : VFS_PATH_MAX);
    if (ret > 0 && !copy_to_user(proc_current()->root_pt, buf_va, buf, (size_t)ret)) {
        ret = -EFAULT;
    }
    kfree(buf);
    return ret;
}

// Make `vn` the working directory, consuming the reference.
static long change_dir(struct vnode *vn)
{
    int err = vn->type != VNODE_DIR ? -ENOTDIR : vfs_access(vn, X_OK, true);
    if (err == 0) {
        struct proc_group *g = proc_current()->group;
        spin_lock(&g->lock);
        struct vnode *old = g->cwd;
        g->cwd = vn;
        spin_unlock(&g->lock);
        vn = old;
    }
    vnode_put(vn);
    return err;
}

static long sys_chdir(vaddr_t path_va)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    struct vnode *vn = NULL;
    int err = get_vnode_at(AT_FDCWD, path_va, 0, &vn);
    return err != 0 ? err : change_dir(vn);
}

static long sys_fchdir(int fd)
{
    int err = 0;
    struct file *f = cap_fd_get(proc_current(), fd, CAP_FCHDIR, &err);
    return f ? change_dir(vnode_get(f->vnode)) : err;
}

static long sys_mkdirat(int dirfd, vaddr_t path_va, uint32_t mode)
{
    char *path;
    struct vnode *dir;
    int err = get_path_at_cap(dirfd, path_va, CAP_LOOKUP | CAP_CREATE, &path, &dir, NULL);
    if (err == 0) {
        err = vfs_mkdirat(dir, path, mode);
        kfree(path);
    }
    return err;
}

static long sys_mknodat(int dirfd, vaddr_t path_va, uint32_t mode, uint64_t dev)
{
    char *path;
    struct vnode *dir;
    int err = get_path_at_cap(dirfd, path_va, CAP_LOOKUP | CAP_CREATE, &path, &dir, NULL);
    if (err == 0) {
        err = vfs_mknodat(dir, path, mode, dev);
        kfree(path);
    }
    return err;
}

static long sys_unlinkat(int dirfd, vaddr_t path_va, int flags)
{
    char *path;
    struct vnode *dir;
    int err = get_path_at_cap(dirfd, path_va, CAP_LOOKUP | CAP_UNLINKAT, &path, &dir, NULL);
    if (err == 0) {
        err = vfs_unlinkat(dir, path, (flags & AT_REMOVEDIR) != 0);
        kfree(path);
    }
    return err;
}

static long sys_symlinkat(vaddr_t target_va, int dirfd, vaddr_t path_va)
{
    char *target;
    char *path;
    struct vnode *dir;
    int err = get_path(target_va, &target);
    if (err != 0) {
        return err;
    }
    err = get_path_at_cap(dirfd, path_va, CAP_LOOKUP | CAP_CREATE, &path, &dir, NULL);
    if (err == 0) {
        err = vfs_symlinkat(target, dir, path);
        kfree(path);
    }
    kfree(target);
    return err;
}

struct path_pair {
    char *old_path, *new_path;
    struct vnode *old_dir, *new_dir;
};

static int get_path_pair_cap(int olddirfd, vaddr_t old_va, uint64_t old_need,
                             int newdirfd, vaddr_t new_va, uint64_t new_need,
                             struct path_pair *pp)
{
    int err = get_path_at_cap(olddirfd, old_va, old_need, &pp->old_path, &pp->old_dir, NULL);
    if (err == 0) {
        err = get_path_at_cap(newdirfd, new_va, new_need, &pp->new_path, &pp->new_dir, NULL);
        if (err != 0) {
            kfree(pp->old_path);
        }
    }
    return err;
}

static long sys_linkat(int olddirfd, vaddr_t old_va, int newdirfd, vaddr_t new_va, int flags)
{
    struct path_pair pp;
    int err = get_path_pair_cap(olddirfd, old_va, CAP_LOOKUP,
                                newdirfd, new_va, CAP_LOOKUP | CAP_CREATE, &pp);
    if (err == 0) {
        err = vfs_linkat(pp.old_dir, pp.old_path, pp.new_dir, pp.new_path, (flags & AT_SYMLINK_FOLLOW) != 0);
        kfree(pp.old_path);
        kfree(pp.new_path);
    }
    return err;
}

static long sys_renameat2(int olddirfd, vaddr_t old_va, int newdirfd, vaddr_t new_va, uint32_t flags)
{
    if (flags & ~1U) { // Only RENAME_NOREPLACE
        return -EINVAL;
    }
    struct path_pair pp;
    int err = get_path_pair_cap(olddirfd, old_va, CAP_LOOKUP | CAP_RENAMEAT,
                                newdirfd, new_va, CAP_LOOKUP | CAP_RENAMEAT, &pp);
    if (err == 0) {
        err = vfs_renameat(pp.old_dir, pp.old_path, pp.new_dir, pp.new_path, flags != 0);
        kfree(pp.old_path);
        kfree(pp.new_path);
    }
    return err;
}

static long sys_readlinkat(int dirfd, vaddr_t path_va, vaddr_t buf_va, size_t size)
{
    if (size == 0) {
        return -EINVAL;
    }
    struct vnode *vn = NULL;
    long ret = get_vnode_at(dirfd, path_va, AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH, &vn);
    if (ret != 0) {
        return ret;
    }
    char *buf = (char *)kmalloc(VFS_PATH_MAX);
    ret = vfs_readlink(vn, buf, size < VFS_PATH_MAX ? size : VFS_PATH_MAX);
    if (ret > 0 && !copy_to_user(proc_current()->root_pt, buf_va, buf, (size_t)ret)) {
        ret = -EFAULT;
    }
    kfree(buf);
    vnode_put(vn);
    return ret;
}

static long sys_truncate(vaddr_t path_va, int64_t length)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    if (length < 0) {
        return -EINVAL;
    }
    struct vnode *vn = NULL;
    int err = get_vnode_at(AT_FDCWD, path_va, 0, &vn);
    if (err == 0) {
        err = vn->type == VNODE_DIR ? -EISDIR : vfs_access(vn, W_OK, true);
        size_t none = 0;
        if (err == 0 && (size_t)length > vn->size) {
            err = vfs_fsize_limit((size_t)length, &none);
        }
        if (err == 0) {
            err = vfs_truncate(vn, (size_t)length);
        }
        vnode_put(vn);
    }
    return err;
}

static long sys_ftruncate(int fd, int64_t length)
{
    int err = 0;
    struct file *f = cap_fd_get(proc_current(), fd, CAP_FTRUNCATE, &err);
    if (!f) {
        return err;
    }
    if (length < 0 || (f->flags & O_ACCMODE) == O_RDONLY) {
        return -EINVAL;
    }
    size_t none = 0;
    if ((size_t)length > f->vnode->size && f->vnode->type == VNODE_FILE) {
        err = vfs_fsize_limit((size_t)length, &none);
        if (err) {
            return err;
        }
    }
    return vfs_truncate(f->vnode, (size_t)length);
}

static long sys_fallocate(int fd, int mode, int64_t offset, int64_t len)
{
    int err = 0;
    struct file *f = cap_fd_get(proc_current(), fd, CAP_WRITE, &err);
    if (!f) {
        return err;
    }
    if ((f->flags & O_ACCMODE) == O_RDONLY) {
        return -EBADF;
    }
    if (offset < 0 || len <= 0) {
        return -EINVAL;
    }
    if (f->vnode->type == VNODE_PIPE) {
        return -ESPIPE;
    }
    if (f->vnode->type != VNODE_FILE) {
        return -ENODEV;
    }
    if (mode != 0) {
        return -EOPNOTSUPP;
    }
    if ((uint64_t)offset > 0x7fffffffffffffffULL - (uint64_t)len) {
        return -EFBIG;
    }
    uint64_t end = (uint64_t)offset + (uint64_t)len;
    if (end > f->vnode->size) {
        size_t none = 0;
        err = vfs_fsize_limit((size_t)end, &none);
        if (err) {
            return err;
        }
        return vfs_truncate(f->vnode, (size_t)end);
    }
    return 0;
}

static long sys_fadvise64(int fd, int64_t offset, int64_t len, int advice)
{
    (void)offset;
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->type == VNODE_PIPE || f->vnode->type == VNODE_SOCKET) {
        return -ESPIPE;
    }
    if (len < 0 || advice < 0 || advice > 5) {
        return -EINVAL;
    }
    return 0;
}

static long copy_stat(struct vnode *vn, vaddr_t stat_va)
{
    struct linux_stat st;
    vfs_stat(vn, &st);
    return copy_to_user(proc_current()->root_pt, stat_va, &st, sizeof(st)) ? 0 : -EFAULT;
}

static long sys_newfstatat(int dirfd, vaddr_t path_va, vaddr_t stat_va, int flags)
{
    struct vnode *vn = NULL;
    long ret = path_va ? get_vnode_at(dirfd, path_va, flags, &vn) : -EFAULT;
    if (ret == 0) {
        ret = copy_stat(vn, stat_va);
        vnode_put(vn);
    }
    return ret;
}

static long sys_faccessat(int dirfd, vaddr_t path_va, int mode, int flags)
{
    if (mode & ~7) {
        return -EINVAL;
    }
    struct vnode *vn = NULL;
    long ret = get_vnode_at(dirfd, path_va, flags & ~AT_EACCESS, &vn);
    if (ret == 0) {
        ret = vfs_access(vn, mode, (flags & AT_EACCESS) != 0);
        vnode_put(vn);
    }
    return ret;
}

static long set_attr_at(int dirfd, vaddr_t path_va, int flags, const struct vattr *attr, bool times_now)
{
    uint64_t fd_rights = 0;
    if (attr->set_mode) fd_rights |= CAP_FCHMOD;
    if (attr->set_uid || attr->set_gid) fd_rights |= CAP_FCHOWN;
    if (attr->set_atime || attr->set_mtime) fd_rights |= CAP_FUTIMES;
    struct vnode *vn = NULL;
    long ret = get_vnode_at_cap(dirfd, path_va, flags, fd_rights, CAP_LOOKUP | fd_rights, &vn);
    if (ret == 0) {
        ret = vfs_setattr(vn, attr, times_now);
        vnode_put(vn);
    }
    return ret;
}

static long sys_fchmodat2(int dirfd, vaddr_t path_va, uint32_t mode, int flags)
{
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) {
        return -EINVAL;
    }
    if (flags & AT_SYMLINK_NOFOLLOW) {
        return -EOPNOTSUPP;
    }
    if (!path_va) {
        return -EFAULT;
    }
    struct vattr attr = {.set_mode = true, .mode = mode};
    return set_attr_at(dirfd, path_va, flags, &attr, false);
}

static long sys_chown(int dirfd, vaddr_t path_va, uint32_t uid, uint32_t gid, int flags)
{
    struct vattr attr = {.set_uid = uid != ~0U, .set_gid = gid != ~0U, .uid = uid, .gid = gid};
    return set_attr_at(dirfd, path_va, flags, &attr, false);
}

static long sys_utimensat(int dirfd, vaddr_t path_va, vaddr_t times_va, int flags)
{
    enum { UTIME_NOW = 0x3fffffff, UTIME_OMIT = 0x3ffffffe };
    struct timespec ts[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
    if (times_va && !copy_from_user(proc_current()->root_pt, ts, times_va, sizeof(ts))) {
        return -EFAULT;
    }
    uint64_t ns[2];
    bool set[2];
    for (int i = 0; i < 2; i++) {
        set[i] = ts[i].tv_nsec != UTIME_OMIT;
        if (ts[i].tv_nsec == UTIME_NOW) {
            ns[i] = realtime_ns();
        } else if (set[i] && (ts[i].tv_sec < 0 || (uint64_t)ts[i].tv_nsec >= 1000000000UL)) {
            return -EINVAL;
        } else {
            ns[i] = (uint64_t)ts[i].tv_sec * 1000000000UL + (uint64_t)ts[i].tv_nsec;
        }
    }
    struct vattr attr = {.set_atime = set[0], .set_mtime = set[1], .atime = ns[0], .mtime = ns[1]};
    return set_attr_at(dirfd, path_va, flags, &attr,
                       ts[0].tv_nsec == UTIME_NOW && ts[1].tv_nsec == UTIME_NOW);
}

static long copy_statfs(struct vnode *vn, vaddr_t buf_va)
{
    struct linux_statfs st;
    vfs_statfs(vn, &st);
    return copy_to_user(proc_current()->root_pt, buf_va, &st, sizeof(st)) ? 0 : -EFAULT;
}

static long sys_statfs(vaddr_t path_va, vaddr_t buf_va)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    struct vnode *vn = NULL;
    long ret = get_vnode_at(AT_FDCWD, path_va, 0, &vn);
    if (ret == 0) {
        ret = copy_statfs(vn, buf_va);
        vnode_put(vn);
    }
    return ret;
}

static long sys_fstatfs(int fd, vaddr_t buf_va)
{
    int err = 0;
    struct file *f = cap_fd_get(proc_current(), fd, CAP_FSTAT, &err);
    return f ? copy_statfs(f->vnode, buf_va) : err;
}

// ===== Credentials =====

static long sys_setresid(bool group_ids, uint32_t r, uint32_t e, uint32_t s)
{
    struct proc_group *g = proc_current()->group;
    uint32_t *real = group_ids ? &g->gid : &g->uid;
    uint32_t *eff = group_ids ? &g->egid : &g->euid;
    uint32_t *saved = group_ids ? &g->sgid : &g->suid;
    const uint32_t want[3] = {r, e, s};
    for (int i = 0; i < 3; i++) {
        if (g->euid != 0 && want[i] != ~0U && want[i] != *real && want[i] != *eff && want[i] != *saved) {
            return -EPERM;
        }
    }
    if (r != ~0U) *real = r;
    if (e != ~0U) *eff = e;
    if (s != ~0U) *saved = s;
    return 0;
}

static long sys_setreid(bool group_ids, uint32_t r, uint32_t e)
{
    const struct proc_group *g = proc_current()->group;
    uint32_t old_real = group_ids ? g->gid : g->uid;
    // The saved ID follows the new effective ID if the real ID is set or the two now differ.
    uint32_t s = (r != ~0U || (e != ~0U && e != old_real)) ? (e != ~0U ? e : group_ids ? g->egid : g->euid) : ~0U;
    return sys_setresid(group_ids, r, e, s);
}

static long sys_setid(bool group_ids, uint32_t id)
{
    bool root = proc_current()->group->euid == 0;
    return id == ~0U ? -EINVAL : sys_setresid(group_ids, root ? id : ~0U, id, root ? id : ~0U);
}

static long sys_getresid(bool group_ids, vaddr_t r_va, vaddr_t e_va, vaddr_t s_va)
{
    const struct proc_group *g = proc_current()->group;
    paddr_t pt = proc_current()->root_pt;
    bool ok = copy_to_user(pt, r_va, group_ids ? &g->gid : &g->uid, sizeof(uint32_t)) &&
              copy_to_user(pt, e_va, group_ids ? &g->egid : &g->euid, sizeof(uint32_t)) &&
              copy_to_user(pt, s_va, group_ids ? &g->sgid : &g->suid, sizeof(uint32_t));
    return ok ? 0 : -EFAULT;
}

static long sys_getgroups(int size, vaddr_t list_va)
{
    const struct proc_group *g = proc_current()->group;
    if (size < 0 || (size > 0 && size < g->ngroups)) {
        return -EINVAL;
    }
    if (size > 0 && !copy_to_user(proc_current()->root_pt, list_va, g->groups,
                                  (size_t)g->ngroups * sizeof(uint32_t))) {
        return -EFAULT;
    }
    return g->ngroups;
}

static long sys_setgroups(int size, vaddr_t list_va)
{
    struct proc_group *g = proc_current()->group;
    uint32_t list[PROC_MAX_GROUPS];
    if (g->euid != 0) {
        return -EPERM;
    }
    if (size < 0 || size > PROC_MAX_GROUPS) {
        return -EINVAL;
    }
    if (!copy_from_user(proc_current()->root_pt, list, list_va, (size_t)size * sizeof(uint32_t))) {
        return -EFAULT;
    }
    memcpy(g->groups, list, (size_t)size * sizeof(uint32_t));
    g->ngroups = size;
    return 0;
}

static long sys_sched_getaffinity(int tid, size_t cpusetsize, vaddr_t mask_va)
{
    if (cpusetsize < sizeof(uint64_t) || cpusetsize % sizeof(uint64_t) != 0) {
        return -EINVAL;
    }
    uint64_t mask = 0;
    long err = proc_sched_getaffinity(tid, &mask);
    if (err != 0) {
        return err;
    }
    if (!copy_to_user(proc_current()->root_pt, mask_va, &mask, sizeof(mask))) {
        return -EFAULT;
    }
    if (cpusetsize > sizeof(mask)) {
        static const uint8_t zeros[120] = {0};
        size_t extra = cpusetsize - sizeof(mask);
        if (extra > sizeof(zeros)) {
            extra = sizeof(zeros);
        }
        if (!copy_to_user(proc_current()->root_pt, mask_va + sizeof(mask), zeros, extra)) {
            return -EFAULT;
        }
    }
    return (long)sizeof(mask);
}

static long sys_sched_setaffinity(int tid, size_t cpusetsize, vaddr_t mask_va)
{
    uint64_t mask = 0;
    if (cpusetsize < sizeof(uint64_t) ? cpusetsize == 0 : false) {
        return -EINVAL;
    }
    size_t n = cpusetsize < sizeof(mask) ? cpusetsize : sizeof(mask);
    if (!copy_from_user(proc_current()->root_pt, &mask, mask_va, n)) {
        return -EFAULT;
    }
    return proc_sched_setaffinity(tid, mask);
}

static long sys_sched_setscheduler(int tid, int policy, vaddr_t param_va)
{
    int prio = 0;
    if (!param_va || !copy_from_user(proc_current()->root_pt, &prio, param_va, sizeof(prio))) {
        return param_va ? -EFAULT : -EINVAL;
    }
    return policy < 0 ? -EINVAL : proc_sched_set(tid, policy, prio);
}

static long sys_sched_getparam(int tid, vaddr_t param_va, bool want_policy)
{
    int policy = 0;
    int prio = 0;
    long err = proc_sched_get(tid, &policy, &prio);
    if (err != 0 || want_policy) {
        return err != 0 ? err : policy;
    }
    return copy_to_user(proc_current()->root_pt, param_va, &prio, sizeof(prio)) ? 0 : -EFAULT;
}

// Linux's struct sched_attr: version 0 is 48 bytes, version 1 (with the util clamps) 56
#define SCHED_ATTR_SIZE_VER0 48U
#define SCHED_ATTR_SIZE_VER1 56U
struct sched_attr_abi {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime, sched_deadline, sched_period;
    uint32_t sched_util_min, sched_util_max;
};

static long sys_sched_setattr(int tid, vaddr_t attr_va, unsigned flags)
{
    struct process *cur = proc_current();
    uint32_t size = 0;
    if (!attr_va || tid < 0 || flags != 0) {
        return -EINVAL;
    }
    if (!copy_from_user(cur->root_pt, &size, attr_va, sizeof(size))) {
        return -EFAULT;
    }
    size = size == 0 ? SCHED_ATTR_SIZE_VER0 : size;
    if (size < SCHED_ATTR_SIZE_VER0 || size > 4096) {
        uint32_t want = SCHED_ATTR_SIZE_VER1;
        copy_to_user(cur->root_pt, attr_va, &want, sizeof(want));
        return -E2BIG;
    }
    struct sched_attr_abi attr = {0};
    size_t n = size < sizeof(attr) ? size : sizeof(attr);
    if (!copy_from_user(cur->root_pt, &attr, attr_va, n)) {
        return -EFAULT;
    }
    for (size_t off = sizeof(attr); off < size; off++) { // A newer caller's fields must be unused
        uint8_t byte = 0;
        if (!copy_from_user(cur->root_pt, &byte, attr_va + off, 1)) {
            return -EFAULT;
        }
        if (byte) {
            uint32_t want = SCHED_ATTR_SIZE_VER1;
            copy_to_user(cur->root_pt, attr_va, &want, sizeof(want));
            return -E2BIG;
        }
    }
    int nice = attr.sched_nice < -20 ? -20 : attr.sched_nice > 19 ? 19 : attr.sched_nice;
    return proc_sched_setattr(tid, attr.sched_policy, attr.sched_flags, nice, attr.sched_priority);
}

static long sys_sched_getattr(int tid, vaddr_t attr_va, unsigned usize, unsigned flags)
{
    if (!attr_va || tid < 0 || flags != 0 || usize < SCHED_ATTR_SIZE_VER0 || usize > 4096) {
        return -EINVAL;
    }
    struct sched_attr_abi attr = {0};
    int nice = 0;
    long err = proc_sched_getattr(tid, &attr.sched_policy, &nice, &attr.sched_priority);
    if (err) {
        return err;
    }
    attr.sched_nice = nice;
    attr.sched_util_max = 1024; // No clamping
    attr.size = usize < sizeof(attr) ? usize : (uint32_t)sizeof(attr);
    return copy_to_user(proc_current()->root_pt, attr_va, &attr, attr.size) ? 0 : -EFAULT;
}

static long sys_sched_rr_get_interval(int tid, vaddr_t ts_va)
{
    int policy, prio;
    long err = proc_sched_get(tid, &policy, &prio);
    int64_t ts[2] = {0, policy == 1 ? 0 : 10000000}; // FIFO has no time slice; others one tick
    if (err != 0) {
        return err;
    }
    return copy_to_user(proc_current()->root_pt, ts_va, ts, sizeof(ts)) ? 0 : -EFAULT;
}

static long sys_openat(int dirfd, vaddr_t path_va, int flags, uint32_t mode)
{
    uint64_t need = CAP_LOOKUP;
    int acc = flags & O_ACCMODE;
    if (!(flags & O_PATH)) {
        if (acc == O_RDONLY || acc == O_RDWR) {
            need |= CAP_READ;
        }
        if (acc == O_WRONLY || acc == O_RDWR) {
            need |= CAP_WRITE;
        }
        if (flags & O_CREAT) {
            need |= CAP_CREATE;
        }
        if (flags & O_TRUNC) {
            need |= CAP_FTRUNCATE;
        }
    }
    char *path;
    struct vnode *dir;
    uint64_t dir_rights = CAP_ALL;
    int err = get_path_at_cap(dirfd, path_va, need, &path, &dir, &dir_rights);
    if (err != 0) {
        return err;
    }
    struct file *f = NULL;
    err = vfs_openat(dir, path, flags, mode, &f);
    kfree(path);
    if (err != 0) {
        return err;
    }
    if (dir) {
        f->rights &= dir_rights;
    }
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

static long sys_close(int fd)
{
    return proc_fd_close(proc_current(), fd);
}

static long sys_dup(int oldfd)
{
    return proc_fd_dup(proc_current(), oldfd);
}

static long sys_dup3(int oldfd, int newfd, int flags)
{
    if (oldfd == newfd) {
        return -EINVAL;
    }
    return proc_fd_dup3(proc_current(), oldfd, newfd, (flags & O_CLOEXEC) != 0);
}

static long add_seals(struct file *f, uint32_t seals)
{
    struct vnode *vn = f->vnode;
    if (!(vn->seals & VNODE_SEALABLE) || (seals & ~F_SEAL_ALL)) {
        return -EINVAL;
    }
    if ((f->flags & O_ACCMODE) == O_RDONLY) {
        return -EPERM;
    }
    if (vn->seals & F_SEAL_SEAL) {
        return -EPERM;
    }
    if ((seals & F_SEAL_WRITE) && __atomic_load_n(&vn->shared_writers, __ATOMIC_RELAXED) > 0) {
        return -EBUSY; // A shared mapping could still write to it
    }
    vn->seals |= seals;
    return 0;
}

static long sys_fcntl(int fd, int cmd, uint64_t arg)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    switch (cmd) {
    case 0: // F_DUPFD
        return proc_fd_dup_min(p, fd, (int)arg, false);
    case 1030: // F_DUPFD_CLOEXEC
        return proc_fd_dup_min(p, fd, (int)arg, true);
    case 1: // F_GETFD
        return proc_fd_get_flags(p, fd);
    case 2: // F_SETFD
        return proc_fd_set_flags(p, fd, (uint8_t)arg);
    case 3: // F_GETFL
    case 4: { // F_SETFL
        uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
        if (!(rights & CAP_FCNTL)) {
            return -ENOTCAPABLE;
        }
        if (cmd == 3) {
            return f->flags;
        }
        if (f->flags & O_PATH) {
            return -EBADF; // As Linux: and O_PATH must never be cleared
        }
        // Only O_APPEND and O_NONBLOCK change; the access mode and the open flags stay.
        const int settable = O_APPEND | O_NONBLOCK;
        int old = __atomic_load_n(&f->flags, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&f->flags, &old, (old & ~settable) | ((int)arg & settable), false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
        return 0;
    }
    case 5:  // F_GETLK
    case 6:  // F_SETLK
    case 7:  // F_SETLKW
    case 36: // F_OFD_GETLK
    case 37: // F_OFD_SETLK
    case 38: { // F_OFD_SETLKW
        uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
        if (!(rights & CAP_FLOCK)) {
            return -ENOTCAPABLE;
        }
        bool ofd = cmd >= 36;
        int op = ofd ? cmd - 36 : cmd - 5;
        struct linux_flock fl;
        if (!copy_from_user(p->root_pt, &fl, arg, sizeof(fl))) {
            return -EFAULT;
        }
        long ret = lock_fcntl(f, &fl, ofd, op == 0, op == 2);
        if (ret == 0 && op == 0 && !copy_to_user(p->root_pt, arg, &fl, sizeof(fl))) {
            return -EFAULT;
        }
        return ret;
    }
    case 1033: // F_ADD_SEALS
    case 1034: { // F_GET_SEALS
        uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
        if (!(rights & CAP_FCNTL)) {
            return -ENOTCAPABLE;
        }
        if (cmd == 1033) {
            return add_seals(f, (uint32_t)arg);
        }
        return (f->vnode->seals & VNODE_SEALABLE) ? (long)(f->vnode->seals & F_SEAL_ALL) : -EINVAL;
    }
    default:
        return -EINVAL;
    }
}

// An unnamed tmpfs file. /proc/PID/maps and /proc/PID/fd show it as /memfd:NAME (deleted).
static long sys_memfd_create(vaddr_t name_va, unsigned int flags)
{
    enum { MFD_CLOEXEC = 1, MFD_ALLOW_SEALING = 2, MFD_NOEXEC_SEAL = 8, MFD_EXEC = 0x10 };
    struct process *p = proc_current();
    if (flags & ~(unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL | MFD_EXEC)) {
        return -EINVAL; // MFD_HUGETLB and the huge page sizes
    }
    char name[250];
    if (!copy_str_from_user(p->root_pt, name, name_va, sizeof(name))) {
        return -EFAULT;
    }
    struct vnode *vn = tmpfs_create_anonymous(0);
    vn->mode = S_IFREG | 0777;
    // Without MFD_ALLOW_SEALING the file is born sealed against further seals.
    vn->seals = VNODE_SEALABLE |
                ((flags & (MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL)) ? 0 : F_SEAL_SEAL);
    size_t n = 0;
    while (name[n]) {
        n++;
    }
    vn->path = (char *)kmalloc(n + 18);
    memcpy(vn->path, "/memfd:", 7);
    memcpy(vn->path + 7, name, n);
    memcpy(vn->path + 7 + n, " (deleted)", 11);
    struct file *f = vfs_file_from_vnode(vn, O_RDWR);
    int fd = proc_fd_alloc_flags(p, f, (flags & MFD_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

static long sys_pipe2(vaddr_t pipefd_va, int flags)
{
    struct process *p = proc_current();
    struct file *rf = NULL;
    struct file *wf = NULL;
    int err = vfs_pipe(&rf, &wf);
    if (err != 0) {
        return err;
    }

    rf->flags |= flags & O_NONBLOCK;
    wf->flags |= flags & O_NONBLOCK;
    uint8_t fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    int rfd = proc_fd_alloc_flags(p, rf, fd_flags);
    if (rfd < 0) {
        vfs_close(rf);
        vfs_close(wf);
        return rfd;
    }
    int wfd = proc_fd_alloc_flags(p, wf, fd_flags);
    if (wfd < 0) {
        proc_fd_close(p, rfd);
        vfs_close(wf);
        return wfd;
    }

    int32_t fds[2] = {rfd, wfd};
    if (!copy_to_user(p->root_pt, pipefd_va, fds, sizeof(fds))) {
        proc_fd_close(p, rfd);
        proc_fd_close(p, wfd);
        return -EFAULT;
    }
    return 0;
}

static long sys_getdents64(int fd, vaddr_t buf_va, size_t count)
{
    struct process *p = proc_current();
    int err = 0;
    struct file *f = cap_fd_get(p, fd, CAP_READ, &err);
    if (!f) {
        return err;
    }
    if (count == 0) {
        return 0;
    }
    size_t cap = (count < 1024) ? count : 1024;
    uint8_t kbuf[1024]; // Holds at least three entries of maximum length
    ssize_t n = vfs_getdents64(f, kbuf, cap);
    if (n <= 0) {
        return (long)n;
    }
    if (!copy_to_user(p->root_pt, buf_va, kbuf, (size_t)n)) {
        return -EFAULT;
    }
    return (long)n;
}

static long sys_lseek(int fd, int64_t offset, int whence)
{
    int err = 0;
    struct file *f = cap_fd_get(proc_current(), fd, CAP_SEEK, &err);
    if (!f) {
        return err;
    }
    return vfs_lseek(f, offset, whence);
}

// Read into user memory. Files are read until `count` is satisfied; pipes, terminals, and
// sockets return whatever a single operation yields.
static size_t io_buf_size(const struct file *f, size_t count)
{
    size_t cap = f->vnode->type == VNODE_FILE ? SYS_FILE_IO_BUF_MAX : SYS_IO_BUF_MAX;
    return count < cap ? count : cap;
}

static long read_common(int fd, vaddr_t buf_va, size_t count, bool positioned, size_t offset)
{
    struct process *p = proc_current();
    int cap_err = 0;
    struct file *f = cap_fd_get(p, fd, CAP_READ | (positioned ? CAP_SEEK : 0), &cap_err);
    if (!f) {
        return cap_err;
    }
    if (positioned && f->vnode->type != VNODE_FILE && !vfs_seekable_device(f->vnode)) {
        return -ESPIPE;
    }
    if (f->vnode->type == VNODE_SOCKET) {
        return f->vnode->dev == DEV_SOCKET ? socket_rw(f, buf_va, count, false) : -ENXIO;
    }
    if (count == 0) {
        return 0;
    }
    uint8_t small[SYS_IO_SMALL];
    size_t buf_size = io_buf_size(f, count);
    uint8_t *kbuf = buf_size <= sizeof(small) ? small : (uint8_t *)kmalloc(buf_size);
    size_t total = 0;
    long err = 0;
    do {
        size_t chunk = (count - total < buf_size) ? (count - total) : buf_size;
        ssize_t n = positioned ? vfs_pread(f, kbuf, chunk, offset + total) : vfs_read(f, kbuf, chunk);
        if (n <= 0) {
            err = (long)n;
            break;
        }
        if (!copy_to_user(p->root_pt, buf_va + total, kbuf, (size_t)n)) {
            err = -EFAULT;
            break;
        }
        total += (size_t)n;
        if ((size_t)n < chunk) {
            break;
        }
    } while (total < count && f->vnode->type == VNODE_FILE);
    if (kbuf != small) {
        kfree(kbuf);
    }
    return total > 0 ? (long)total : err;
}

static long write_common(int fd, vaddr_t buf_va, size_t count, bool positioned, size_t offset)
{
    struct process *p = proc_current();
    int cap_err = 0;
    struct file *f = cap_fd_get(p, fd, CAP_WRITE | (positioned ? CAP_SEEK : 0), &cap_err);
    if (!f) {
        return cap_err;
    }
    if (positioned && f->vnode->type != VNODE_FILE && !vfs_seekable_device(f->vnode)) {
        return -ESPIPE;
    }
    if (f->vnode->type == VNODE_SOCKET) {
        return f->vnode->dev == DEV_SOCKET ? socket_rw(f, buf_va, count, true) : -ENXIO;
    }
    if (count == 0) {
        return 0;
    }
    uint8_t small[SYS_IO_SMALL];
    size_t buf_size = io_buf_size(f, count);
    uint8_t *kbuf = buf_size <= sizeof(small) ? small : (uint8_t *)kmalloc(buf_size);
    size_t total = 0;
    long err = 0;
    while (total < count) {
        size_t chunk = (count - total < buf_size) ? (count - total) : buf_size;
        if (!copy_from_user(p->root_pt, kbuf, buf_va + total, chunk)) {
            err = -EFAULT;
            break;
        }
        ssize_t n = positioned ? vfs_pwrite(f, kbuf, chunk, offset + total) : vfs_write(f, kbuf, chunk);
        if (n < 0) {
            err = (long)n;
            break;
        }
        total += (size_t)n;
        if ((size_t)n < chunk) {
            break;
        }
    }
    if (kbuf != small) {
        kfree(kbuf);
    }
    if (err == -EPIPE) {
        proc_send_thread_signal(p->tgid, p->pid, SIGPIPE);
    }
    return total > 0 ? (long)total : err;
}

// ===== Mounts, chroot, and inotify =====

static long sys_mount(vaddr_t source_va, vaddr_t target_va, vaddr_t type_va, unsigned long flags, vaddr_t data_va)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    char *source = NULL, *target = NULL, *type = NULL, *data = NULL;
    int err = get_path(target_va, &target);
    if (err == 0 && source_va) {
        err = get_path(source_va, &source);
    }
    if (err == 0 && type_va) {
        err = get_path(type_va, &type);
    }
    if (err == 0 && data_va) {
        err = get_path(data_va, &data); // Options as text; up to a path's length
    }
    if (err == 0) {
        err = vfs_mount_fs(source, target, type, flags, data);
    }
    kfree(source);
    kfree(target);
    kfree(type);
    kfree(data);
    return err;
}

static long sys_umount2(vaddr_t target_va, int flags)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    char *target = NULL;
    int err = get_path(target_va, &target);
    if (err == 0) {
        err = vfs_umount(target, flags);
        kfree(target);
    }
    return err;
}

static long sys_chroot(vaddr_t path_va)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    struct vnode *vn = NULL;
    int err = get_vnode_at(AT_FDCWD, path_va, 0, &vn);
    return err != 0 ? err : vfs_chroot(vn);
}

static long sys_inotify_add_watch(int fd, vaddr_t path_va, uint32_t mask)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    struct vnode *vn = NULL;
    int err = get_vnode_at(AT_FDCWD, path_va, (mask & 0x02000000) ? AT_SYMLINK_NOFOLLOW : 0, &vn);
    if (err != 0) {
        return err;
    }
    err = vfs_access(vn, R_OK, true);
    long ret = err != 0 ? err : inotify_add_watch(f, vn, mask);
    vnode_put(vn);
    return ret;
}

static long sys_inotify_rm_watch(int fd, int wd)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    return f ? inotify_rm_watch(f, wd) : -EBADF;
}

// ===== splice, tee, and copy_file_range =====

#define SPLICE_F_NONBLOCK 2

// Read an optional loff_t position from user space; `*pos` stays -1 without one.
static int get_offset(vaddr_t va, int64_t *pos)
{
    *pos = -1;
    if (va && !copy_from_user(proc_current()->root_pt, pos, va, sizeof(*pos))) {
        return -EFAULT;
    }
    return va && *pos < 0 ? -EINVAL : 0;
}

// Move up to `len` bytes from `in` to `out` through a kernel buffer, at the given positions
// (-1: the file's own). Returns bytes moved and advances the positions it used.
static long move_bytes(struct file *in, int64_t *in_pos, struct file *out, int64_t *out_pos, size_t len,
                       bool nonblock)
{
    len = len < SYS_IO_BUF_MAX ? len : SYS_IO_BUF_MAX;
    if (len == 0) {
        return 0;
    }
    uint8_t *kbuf = kmalloc(len);
    int saved_in = in->flags;
    if (nonblock && in->vnode->type == VNODE_PIPE) {
        in->flags |= O_NONBLOCK;
    }
    ssize_t n = *in_pos >= 0 ? vfs_pread(in, kbuf, len, (size_t)*in_pos) : vfs_read(in, kbuf, len);
    in->flags = saved_in;
    long ret = n;
    if (n > 0) {
        size_t done = 0;
        while (done < (size_t)n) {
            ssize_t w = *out_pos >= 0 ? vfs_pwrite(out, kbuf + done, (size_t)n - done, (size_t)*out_pos + done)
                        : out->vnode->type == VNODE_SOCKET
                            ? (out->vnode->dev == DEV_SOCKET ? socket_write_kernel(out, kbuf + done, (size_t)n - done) : -ENXIO)
                                                           : vfs_write(out, kbuf + done, (size_t)n - done);
            if (w <= 0) {
                ret = done ? (long)done : (w < 0 ? w : -EIO);
                break;
            }
            done += (size_t)w;
        }
        if (done == (size_t)n) {
            ret = (long)done;
        }
        if (ret > 0) {
            *in_pos = *in_pos >= 0 ? *in_pos + ret : -1;
            *out_pos = *out_pos >= 0 ? *out_pos + ret : -1;
        }
    }
    kfree(kbuf);
    return ret;
}

static long sys_splice(int fd_in, vaddr_t off_in_va, int fd_out, vaddr_t off_out_va, size_t len, unsigned flags)
{
    struct process *p = proc_current();
    int in_err = 0, out_err = 0;
    struct file *in = cap_fd_get(p, fd_in, CAP_READ, &in_err);
    struct file *out = cap_fd_get(p, fd_out, CAP_WRITE, &out_err);
    if (!in || !out) {
        return !in ? in_err : out_err;
    }
    if ((in->flags & O_ACCMODE) == O_WRONLY || (out->flags & O_ACCMODE) == O_RDONLY) {
        return -EBADF;
    }
    bool in_pipe = in->vnode->type == VNODE_PIPE;
    bool out_pipe = out->vnode->type == VNODE_PIPE;
    if ((!in_pipe && !out_pipe) || (out->flags & O_APPEND) || in == out) {
        return -EINVAL;
    }
    if ((in_pipe && off_in_va) || (out_pipe && off_out_va)) {
        return -ESPIPE;
    }
    int64_t in_pos, out_pos;
    int err = get_offset(off_in_va, &in_pos);
    if (err == 0) {
        err = get_offset(off_out_va, &out_pos);
    }
    if (err != 0) {
        return err;
    }
    long ret = move_bytes(in, &in_pos, out, &out_pos, len, (flags & SPLICE_F_NONBLOCK) != 0);
    if (ret > 0 && ((off_in_va && !copy_to_user(p->root_pt, off_in_va, &in_pos, sizeof(in_pos))) ||
                    (off_out_va && !copy_to_user(p->root_pt, off_out_va, &out_pos, sizeof(out_pos))))) {
        return -EFAULT;
    }
    if (ret == -EPIPE) {
        proc_send_thread_signal(p->tgid, p->pid, SIGPIPE);
    }
    return ret;
}

static long sys_copy_file_range(int fd_in, vaddr_t off_in_va, int fd_out, vaddr_t off_out_va, size_t len,
                                unsigned flags)
{
    struct process *p = proc_current();
    int in_err = 0, out_err = 0;
    struct file *in = cap_fd_get(p, fd_in, CAP_READ, &in_err);
    struct file *out = cap_fd_get(p, fd_out, CAP_WRITE, &out_err);
    if (!in || !out) {
        return !in ? in_err : out_err;
    }
    if ((in->flags & O_ACCMODE) == O_WRONLY || (out->flags & O_ACCMODE) == O_RDONLY ||
        (out->flags & O_APPEND)) {
        return -EBADF;
    }
    if (flags != 0) {
        return -EINVAL;
    }
    if (in->vnode->type == VNODE_DIR || out->vnode->type == VNODE_DIR) {
        return -EISDIR;
    }
    if (in->vnode->type != VNODE_FILE || out->vnode->type != VNODE_FILE) {
        return -EINVAL;
    }
    int64_t in_pos, out_pos;
    int err = get_offset(off_in_va, &in_pos);
    if (err == 0) {
        err = get_offset(off_out_va, &out_pos);
    }
    if (err != 0) {
        return err;
    }
    int64_t from = in_pos >= 0 ? in_pos : (int64_t)in->offset;
    int64_t to = out_pos >= 0 ? out_pos : (int64_t)out->offset;
    if (in->vnode == out->vnode && from < to + (int64_t)len && to < from + (int64_t)len) {
        return -EINVAL; // Overlapping ranges of one file
    }
    long total = 0;
    while ((size_t)total < len) {
        long n = move_bytes(in, &from, out, &to, len - (size_t)total, false);
        if (n <= 0) {
            if (total == 0) {
                total = n;
            }
            break;
        }
        total += n;
    }
    if (total > 0) {
        if (off_in_va ? !copy_to_user(p->root_pt, off_in_va, &from, sizeof(from)) : false) {
            return -EFAULT;
        }
        if (off_out_va ? !copy_to_user(p->root_pt, off_out_va, &to, sizeof(to)) : false) {
            return -EFAULT;
        }
        if (!off_in_va) {
            in->offset = (size_t)from;
        }
        if (!off_out_va) {
            out->offset = (size_t)to;
        }
    }
    return total;
}

// sendfile(2): copy from a file to any writable descriptor without user buffers.
static long sys_sendfile(int out_fd, int in_fd, vaddr_t off_va, size_t count)
{
    struct process *p = proc_current();
    int in_err = 0, out_err = 0;
    struct file *in = cap_fd_get(p, in_fd, CAP_READ, &in_err);
    struct file *out = cap_fd_get(p, out_fd, CAP_WRITE, &out_err);
    if (!in || !out) {
        return !in ? in_err : out_err;
    }
    if ((in->flags & O_ACCMODE) == O_WRONLY || (out->flags & O_ACCMODE) == O_RDONLY) {
        return -EBADF;
    }
    if (in->vnode->type != VNODE_FILE || (out->flags & O_APPEND)) {
        return -EINVAL;
    }
    int64_t pos = (int64_t)in->offset;
    if (off_va && !copy_from_user(p->root_pt, &pos, off_va, sizeof(pos))) {
        return -EFAULT;
    }
    if (pos < 0) {
        return -EINVAL;
    }
    count = count < MAX_RW_COUNT_SYS ? count : MAX_RW_COUNT_SYS;
    if (count == 0) {
        return 0;
    }
    size_t buf_size = count < SYS_IO_BUF_MAX ? count : SYS_IO_BUF_MAX;
    uint8_t *kbuf = kmalloc(buf_size);
    size_t total = 0;
    long err = 0;
    while (total < count) {
        size_t chunk = count - total < buf_size ? count - total : buf_size;
        ssize_t n = vfs_pread(in, kbuf, chunk, (size_t)pos + total);
        if (n <= 0) {
            err = n;
            break;
        }
        ssize_t w = out->vnode->type == VNODE_SOCKET
                        ? (out->vnode->dev == DEV_SOCKET ? socket_write_kernel(out, kbuf, (size_t)n) : -ENXIO)
                                                     : vfs_write(out, kbuf, (size_t)n);
        if (w < 0) {
            err = w;
            break;
        }
        total += (size_t)w;
        if (w < n) {
            break;
        }
    }
    kfree(kbuf);
    pos += (int64_t)total;
    if (off_va) {
        if (!copy_to_user(p->root_pt, off_va, &pos, sizeof(pos))) {
            return -EFAULT;
        }
    } else {
        in->offset = (size_t)pos;
    }
    if (err == -EPIPE && total == 0) {
        proc_send_thread_signal(p->tgid, p->pid, SIGPIPE);
    }
    return total > 0 ? (long)total : err;
}

static long sys_read(int fd, vaddr_t buf_va, size_t count)
{
    return read_common(fd, buf_va, count, false, 0);
}

static long sys_write(int fd, vaddr_t buf_va, size_t count)
{
    return write_common(fd, buf_va, count, false, 0);
}

static long sys_readv(int fd, vaddr_t iov_va, int iovcnt)
{
    if (iovcnt < 0 || iovcnt > 128) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    int cap_err = 0;
    struct file *f = cap_fd_get(p, fd, CAP_READ, &cap_err);
    if (!f) {
        return cap_err;
    }
    if (f->vnode->type == VNODE_SOCKET) {
        return f->vnode->dev == DEV_SOCKET ? socket_rwv(f, iov_va, iovcnt, false) : -ENXIO;
    }
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct iovec iov;
        if (!copy_from_user(p->root_pt, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov))) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        proc_release_held();
        long n = sys_read(fd, (vaddr_t)iov.iov_base, (size_t)iov.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
        if ((size_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

// Write a short vector with a single operation, so that it is as atomic as write().
static long write_gathered(int fd, const struct iovec *iov, int iovcnt, size_t bytes)
{
    struct process *p = proc_current();
    int cap_err = 0;
    struct file *f = cap_fd_get(p, fd, CAP_WRITE, &cap_err);
    if (!f) {
        return cap_err;
    }
    uint8_t *kbuf = (uint8_t *)kmalloc(bytes);
    size_t used = 0;
    long ret = 0;
    for (int i = 0; i < iovcnt && ret == 0; i++) {
        if (iov[i].iov_len && !copy_from_user(p->root_pt, kbuf + used, iov[i].iov_base, iov[i].iov_len)) {
            ret = -EFAULT;
        }
        used += iov[i].iov_len;
    }
    if (ret == 0) {
        ret = vfs_write(f, kbuf, bytes);
    }
    kfree(kbuf);
    if (ret == -EPIPE) {
        proc_send_thread_signal(p->tgid, p->pid, SIGPIPE);
    }
    return ret;
}

static long sys_writev(int fd, vaddr_t iov_va, int iovcnt)
{
    if (iovcnt < 0 || iovcnt > 128) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    int cap_err = 0;
    struct file *f = cap_fd_get(p, fd, CAP_WRITE, &cap_err);
    if (!f) {
        return cap_err;
    }
    if (f->vnode->type == VNODE_SOCKET) {
        return f->vnode->dev == DEV_SOCKET ? socket_rwv(f, iov_va, iovcnt, true) : -ENXIO;
    }
    struct iovec small[8];
    size_t bytes = 0;
    if (iovcnt <= 8 && copy_from_user(p->root_pt, small, iov_va, (size_t)iovcnt * sizeof(*small))) {
        for (int i = 0; i < iovcnt && bytes <= SYS_IO_BUF_MAX; i++) {
            bytes += small[i].iov_len <= SYS_IO_BUF_MAX ? small[i].iov_len : SYS_IO_BUF_MAX + 1;
        }
        if (bytes > 0 && bytes <= SYS_IO_BUF_MAX) {
            return write_gathered(fd, small, iovcnt, bytes);
        }
    }
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct iovec iov;
        if (!copy_from_user(p->root_pt, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov))) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        proc_release_held();
        long n = sys_write(fd, (vaddr_t)iov.iov_base, (size_t)iov.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
        if ((size_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

static long sys_pread64(int fd, vaddr_t buf_va, size_t count, int64_t offset)
{
    return offset < 0 ? -EINVAL : read_common(fd, buf_va, count, true, (size_t)offset);
}

static long sys_pwrite64(int fd, vaddr_t buf_va, size_t count, int64_t offset)
{
    return offset < 0 ? -EINVAL : write_common(fd, buf_va, count, true, (size_t)offset);
}

static long preadv_pwritev(int fd, vaddr_t iov_va, int iovcnt, int64_t offset, int flags, bool write, bool v2)
{
    if (iovcnt < 0 || iovcnt > 128) {
        return -EINVAL;
    }
    if (flags != 0) {
        return -EOPNOTSUPP;
    }
    if (v2 && offset == -1) {
        return write ? sys_writev(fd, iov_va, iovcnt) : sys_readv(fd, iov_va, iovcnt);
    }
    if (offset < 0) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    int cap_err = 0;
    struct file *f = cap_fd_get(p, fd, write ? CAP_WRITE : CAP_READ, &cap_err);
    if (!f) {
        return cap_err;
    }
    if (f->vnode->type == VNODE_PIPE || f->vnode->type == VNODE_SOCKET) {
        return -ESPIPE;
    }
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct iovec iov;
        if (!copy_from_user(p->root_pt, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov))) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        proc_release_held();
        size_t pos = (size_t)offset + (size_t)total;
        long n = write ? write_common(fd, (vaddr_t)iov.iov_base, (size_t)iov.iov_len, true, pos)
                       : read_common(fd, (vaddr_t)iov.iov_base, (size_t)iov.iov_len, true, pos);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
        if ((size_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

static long sys_fstat(int fd, vaddr_t stat_va)
{
    int err = 0;
    struct file *f = cap_fd_get(proc_current(), fd, CAP_FSTAT, &err);
    return f ? copy_stat(f->vnode, stat_va) : err;
}

static long sys_ioctl(int fd, unsigned long req, vaddr_t arg_va)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    req = (uint32_t)req; // C libraries pass an int, which arrives sign-extended
    switch (req) {
    case FIOCLEX:
    case FIONCLEX:
        return proc_fd_set_flags(p, fd, req == FIOCLEX ? FD_CLOEXEC : 0);
    case FIONBIO: {
        uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
        if (!(rights & CAP_IOCTL)) {
            return -ENOTCAPABLE;
        }
        int32_t on = 0;
        if (!copy_from_user(p->root_pt, &on, arg_va, sizeof(on))) {
            return -EFAULT;
        }
        f->flags = on ? f->flags | O_NONBLOCK : f->flags & ~O_NONBLOCK;
        return 0;
    }
    default:
        break;
    }
    uint64_t rights = __atomic_load_n(&f->rights, __ATOMIC_ACQUIRE);
    if (!(rights & CAP_IOCTL)) {
        return -ENOTCAPABLE;
    }
    if (req == FICLONE) {
        // The target's whole content is replaced: it needs a writable, non-append descriptor
        // with the rights to write and truncate (as FreeBSD asks for copy_file_range's target)
        if ((f->flags & O_PATH) || (f->flags & O_ACCMODE) == O_RDONLY || (f->flags & O_APPEND)) {
            return -EBADF;
        }
        if ((rights & (CAP_WRITE | CAP_FTRUNCATE)) != (CAP_WRITE | CAP_FTRUNCATE)) {
            return -ENOTCAPABLE;
        }
        struct file *src_f = proc_fd_ref((int)arg_va);
        if (!src_f) {
            return -EBADF;
        }
        long rc;
        if ((src_f->flags & O_PATH) || (src_f->flags & O_ACCMODE) == O_WRONLY) {
            rc = -EBADF;
        } else if (!(__atomic_load_n(&src_f->rights, __ATOMIC_ACQUIRE) & CAP_READ)) {
            rc = -ENOTCAPABLE;
        } else {
            rc = vfs_ficlone(src_f->vnode, f->vnode);
        }
        vfs_close(src_f);
        return rc;
    }
    const struct vnode_ops *ops = f->vnode->ops;
    return ops && ops->ioctl ? ops->ioctl(f->vnode, req, arg_va) : -ENOTTY;
}

struct linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

// Install a temporary signal mask for sigsuspend/ppoll/pselect. signal_deliver() restores the
// original one, after any handler that the temporary mask lets through.
static void set_temporary_mask(uint64_t mask)
{
    struct process *p = proc_current();
    p->saved_mask = p->sig_mask;
    p->restore_mask = true;
    p->sig_mask = mask & ~SIG_UNMASKABLE;
}

// Wait until scan() finds a ready descriptor, `deadline` passes, or a signal arrives.
static long poll_wait(int (*scan)(void *), void *arg, uint64_t deadline)
{
    struct poll_table pt;
    for (;;) {
        uint64_t generation = proc_poll_generation();
        poll_table_begin(&pt); // The files scanned say which channels wake this poller
        int ready = scan(arg);
        poll_table_end();
        if (ready != 0) {
            return ready;
        }
        int err = proc_poll_sleep_table(&pt, generation, deadline);
        if (err == -ETIMEDOUT) {
            return 0;
        }
        if (err != 0) {
            return -ERESTARTNOHAND;
        }
    }
}

static int parse_poll_args(vaddr_t tmo_va, vaddr_t mask_va, uint64_t *deadline)
{
    *deadline = 0;
    if (tmo_va != 0) {
        uint64_t ns = 0;
        int err = read_timespec(tmo_va, &ns);
        if (err != 0) {
            return err;
        }
        *deadline = ns == 0 ? 1 : deadline_after(ns); // Always in the past
    }
    if (mask_va != 0) {
        uint64_t mask = 0;
        if (!copy_from_user(proc_current()->root_pt, &mask, mask_va, sizeof(mask))) {
            return -EFAULT;
        }
        set_temporary_mask(mask);
    }
    return 0;
}

struct poll_args {
    struct linux_pollfd *fds;
    size_t n;
};

static int poll_scan(void *arg)
{
    struct poll_args *a = (struct poll_args *)arg;
    int ready = 0;
    for (size_t i = 0; i < a->n; i++) {
        a->fds[i].revents = 0;
        if (a->fds[i].fd >= 0) {
            struct file *f = proc_fd_ref(a->fds[i].fd);
            a->fds[i].revents = f ? vfs_poll_events(f, a->fds[i].events) : POLLNVAL;
            vfs_close(f);
        }
        ready += a->fds[i].revents != 0;
    }
    return ready;
}

// ===== epoll =====

#define EPOLL_BATCH 1024 // Events returned by one call at most

static long sys_epoll_create1(int flags)
{
    if (flags & ~O_CLOEXEC) {
        return -EINVAL;
    }
    struct file *f = epoll_create();
    if (!f) {
        return -ENOMEM;
    }
    int fd = proc_fd_alloc_flags(proc_current(), f, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}

static long sys_epoll_ctl(int epfd, int op, int fd, vaddr_t event_va)
{
    struct process *p = proc_current();
    struct epoll_event ev = {0};
    if (op != EPOLL_CTL_DEL && !copy_from_user(p->root_pt, &ev, event_va, sizeof(ev))) {
        return -EFAULT;
    }
    struct file *epf = proc_fd_get(p, epfd);
    struct file *target = proc_fd_get(p, fd);
    if (!epf || !target) {
        return -EBADF;
    }
    if (op != EPOLL_CTL_DEL &&
        !(__atomic_load_n(&target->rights, __ATOMIC_ACQUIRE) & CAP_EVENT)) {
        return -ENOTCAPABLE;
    }
    return epoll_ctl(epf, op, fd, target, op == EPOLL_CTL_DEL ? NULL : &ev);
}

struct epoll_wait_args {
    struct file *epf;
    struct epoll_event *events;
    int max;
};

static int epoll_wait_scan(void *arg)
{
    struct epoll_wait_args *a = (struct epoll_wait_args *)arg;
    return epoll_scan(a->epf, a->events, a->max);
}

// epoll_pwait() and epoll_pwait2(): `timeout_ns` < 0 waits without a deadline.
static long epoll_wait_common(int epfd, vaddr_t events_va, int maxevents, int64_t timeout_ns,
                              vaddr_t mask_va, size_t mask_size)
{
    struct process *p = proc_current();
    if (maxevents <= 0 || maxevents > (int)(0x7fffffff / sizeof(struct epoll_event))) {
        return -EINVAL;
    }
    struct file *epf = proc_fd_get(p, epfd);
    if (!epf) {
        return -EBADF;
    }
    if (!epoll_is_instance(epf->vnode)) {
        return -EINVAL;
    }
    if (mask_va != 0) {
        uint64_t mask = 0;
        if (mask_size != sizeof(mask)) {
            return -EINVAL;
        }
        if (!copy_from_user(p->root_pt, &mask, mask_va, sizeof(mask))) {
            return -EFAULT;
        }
        set_temporary_mask(mask);
    }
    struct epoll_wait_args args = {.epf = epf, .max = maxevents < EPOLL_BATCH ? maxevents : EPOLL_BATCH};
    args.events = kmalloc((size_t)args.max * sizeof(struct epoll_event));
    if (!args.events) {
        return -ENOMEM;
    }
    uint64_t deadline = timeout_ns < 0 ? 0 : timeout_ns == 0 ? 1 : deadline_after((uint64_t)timeout_ns);
    long ret = poll_wait(epoll_wait_scan, &args, deadline);
    if (ret == -ERESTARTNOHAND) {
        ret = -EINTR; // Linux never restarts epoll_wait
    }
    if (ret > 0) {
        // The user structure is 16 bytes: events, padding, data.
        for (long i = 0; i < ret; i++) {
            uint64_t raw[2] = {args.events[i].events, args.events[i].data};
            if (!copy_to_user(p->root_pt, events_va + (vaddr_t)i * sizeof(raw), raw, sizeof(raw))) {
                ret = -EFAULT;
                break;
            }
        }
    }
    kfree(args.events);
    return ret;
}

static long sys_epoll_pwait2(int epfd, vaddr_t events_va, int maxevents, vaddr_t tmo_va,
                             vaddr_t mask_va, size_t mask_size)
{
    int64_t timeout_ns = -1;
    if (tmo_va != 0) {
        uint64_t ns = 0;
        int err = read_timespec(tmo_va, &ns);
        if (err != 0) {
            return err;
        }
        timeout_ns = (int64_t)ns;
    }
    return epoll_wait_common(epfd, events_va, maxevents, timeout_ns, mask_va, mask_size);
}

static long sys_ppoll(vaddr_t fds_va, size_t nfds, vaddr_t tmo_va, vaddr_t mask_va)
{
    if (nfds > PROC_MAX_FDS) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    size_t bytes = nfds * sizeof(struct linux_pollfd);
    struct poll_args args = {.fds = kmalloc(bytes + 1), .n = nfds};
    uint64_t deadline;
    long ret = -EFAULT;
    if (nfds == 0 || copy_from_user(p->root_pt, args.fds, fds_va, bytes)) {
        ret = parse_poll_args(tmo_va, mask_va, &deadline);
        if (ret == 0) {
            ret = poll_wait(poll_scan, &args, deadline);
        }
        if (ret >= 0 && nfds > 0 && !copy_to_user(p->root_pt, fds_va, args.fds, bytes)) {
            ret = -EFAULT;
        }
    }
    kfree(args.fds);
    return ret;
}

#define SELECT_WORDS (PROC_MAX_FDS / 64)

struct select_args {
    int nfds;
    uint64_t in[3][SELECT_WORDS]; // read, write, except
    uint64_t out[3][SELECT_WORDS];
};

static int select_scan(void *arg)
{
    struct select_args *a = (struct select_args *)arg;
    int ready = 0;
    memset(a->out, 0, sizeof(a->out));
    for (int fd = 0; fd < a->nfds; fd++) {
        int w = fd / 64;
        uint64_t bit = 1UL << (fd % 64);
        if (!((a->in[0][w] | a->in[1][w] | a->in[2][w]) & bit)) {
            continue;
        }
        struct file *f = proc_fd_ref(fd);
        if (!f) {
            return -EBADF;
        }
        short rev = vfs_poll_events(f, POLLIN | POLLOUT);
        vfs_close(f);
        if ((a->in[0][w] & bit) && (rev & (POLLIN | POLLHUP | POLLERR))) {
            a->out[0][w] |= bit;
            ready++;
        }
        if ((a->in[1][w] & bit) && (rev & (POLLOUT | POLLERR))) {
            a->out[1][w] |= bit;
            ready++;
        }
    }
    return ready;
}

static long sys_pselect6(int nfds, const vaddr_t set_vas[3], vaddr_t tmo_va, vaddr_t sig_va)
{
    if (nfds < 0) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct select_args *args = kzalloc(sizeof(*args));
    if (!args) {
        return -ENOMEM;
    }
    args->nfds = nfds < PROC_MAX_FDS ? nfds : PROC_MAX_FDS;
    size_t bytes = (size_t)(args->nfds + 63) / 64 * sizeof(uint64_t); // Whole words, as Linux
    long ret = 0;
    for (int i = 0; i < 3 && ret == 0; i++) {
        if (set_vas[i] && bytes && !copy_from_user(p->root_pt, args->in[i], set_vas[i], bytes)) {
            ret = -EFAULT;
        }
    }
    uint64_t sigarg[2] = {0, 0}; // {mask pointer, size}
    if (ret == 0 && sig_va && !copy_from_user(p->root_pt, sigarg, sig_va, sizeof(sigarg))) {
        ret = -EFAULT;
    }
    uint64_t deadline;
    if (ret == 0) {
        ret = parse_poll_args(tmo_va, sigarg[0], &deadline);
    }
    if (ret == 0) {
        ret = poll_wait(select_scan, args, deadline);
    }
    for (int i = 0; i < 3 && ret >= 0; i++) {
        if (set_vas[i] && bytes && !copy_to_user(p->root_pt, set_vas[i], args->out[i], bytes)) {
            ret = -EFAULT;
        }
    }
    kfree(args);
    return ret;
}

static long sys_gettimeofday(vaddr_t tv_va)
{
    if (!tv_va) {
        return 0;
    }
    uint64_t ns = realtime_ns();
    struct {
        int64_t tv_sec;
        int64_t tv_usec;
    } tv = {(int64_t)(ns / 1000000000UL), (int64_t)(ns % 1000000000UL / 1000UL)};
    if (!copy_to_user(proc_current()->root_pt, tv_va, &tv, sizeof(tv))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_getrandom(vaddr_t buf_va, size_t len)
{
    uint8_t kbuf[256];
    for (size_t done = 0; done < len;) {
        size_t n = len - done < sizeof(kbuf) ? len - done : sizeof(kbuf);
        random_bytes(kbuf, n);
        if (!copy_to_user(proc_current()->root_pt, buf_va + done, kbuf, n)) {
            return -EFAULT;
        }
        done += n;
    }
    return (long)len;
}

// ===== Program execution =====

struct exec_args {
    char *path;
    const char **argv;
    const char **envp;
    int argc;
    int envc;
    char *strings;
    size_t used;
};

#define EXEC_PTR_PAGES (align_up(2 * PROC_MAX_ARGS * sizeof(char *), PAGE_SIZE) / PAGE_SIZE)
#define EXEC_STR_PAGES (PROC_ARG_MAX / PAGE_SIZE)

static int copy_strings(struct exec_args *a, vaddr_t array_va, const char **out, int *count)
{
    paddr_t pt = proc_current()->root_pt;
    for (*count = 0; array_va != 0; (*count)++) {
        uint64_t str_va = 0;
        if (!copy_from_user(pt, &str_va, array_va + (uint64_t)*count * sizeof(str_va), sizeof(str_va))) {
            return -EFAULT;
        }
        if (str_va == 0) {
            break;
        }
        if (*count == PROC_MAX_ARGS) {
            return -E2BIG;
        }
        char *dst = a->strings + a->used;
        size_t rem = PROC_ARG_MAX - a->used;
        if (rem == 0) {
            return -E2BIG;
        }
        ssize_t n = copy_strn_from_user(pt, dst, str_va, rem);
        if (n == -ENAMETOOLONG) {
            return -E2BIG;
        }
        if (n < 0) {
            return (int)n;
        }
        a->used += (size_t)n;
        out[*count] = dst;
    }
    return 0;
}

static void free_exec_args(struct exec_args *a)
{
    kfree(a->path);
    free_pages((paddr_t)(uintptr_t)a->argv, EXEC_PTR_PAGES + EXEC_STR_PAGES);
}

static int get_exec_args(struct exec_args *a, vaddr_t path_va, vaddr_t argv_va, vaddr_t envp_va)
{
    memset(a, 0, sizeof(*a));
    int err = get_path(path_va, &a->path);
    if (err != 0) {
        return err;
    }
    a->argv = (const char **)(uintptr_t)alloc_pages_try(EXEC_PTR_PAGES + EXEC_STR_PAGES);
    if (!a->argv) {
        kfree(a->path);
        return -ENOMEM;
    }
    a->envp = a->argv + PROC_MAX_ARGS;
    a->strings = (char *)a->argv + EXEC_PTR_PAGES * PAGE_SIZE;
    err = copy_strings(a, argv_va, a->argv, &a->argc);
    if (err == 0) {
        err = copy_strings(a, envp_va, a->envp, &a->envc);
    }
    if (err != 0) {
        free_exec_args(a);
    }
    return err;
}

static long sys_execve(struct trap_frame *tf, vaddr_t path_va, vaddr_t argv_va, vaddr_t envp_va)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    struct exec_args a;
    long ret = get_exec_args(&a, path_va, argv_va, envp_va);
    if (ret == 0) {
        ret = proc_execve(tf, a.path, a.argc, a.argc > 0 ? a.argv : NULL, a.envc, a.envp);
        free_exec_args(&a);
    }
    return ret;
}

static long sys_execveat(struct trap_frame *tf, int dirfd, vaddr_t path_va, vaddr_t argv_va, vaddr_t envp_va, int flags)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) {
        return -EINVAL;
    }
    struct exec_args a;
    long ret = get_exec_args(&a, path_va, argv_va, envp_va);
    if (ret == 0) {
        if ((dirfd == AT_FDCWD || a.path[0] == '/') && flags == 0) {
            ret = proc_execve(tf, a.path, a.argc, a.argc > 0 ? a.argv : NULL, a.envc, a.envp);
        } else {
            // Relative dirfd and AT_EMPTY_PATH need a vnode-based execve_depth().
            ret = -ENOSYS;
        }
        free_exec_args(&a);
    }
    return ret;
}

static long sys_mmap(vaddr_t addr, size_t len, int prot, int flags, int fd, int64_t offset)
{
    struct process *p = proc_current();
    struct file *f = NULL;
    if (!(flags & MAP_ANONYMOUS)) {
        uint64_t need = 0;
        if (prot & PROT_READ) {
            need |= CAP_MMAP_R;
        }
        if ((prot & PROT_WRITE) && (flags & MAP_SHARED)) {
            need |= CAP_MMAP_W;
        }
        if (prot & PROT_EXEC) {
            need |= CAP_MMAP_X;
        }
        int err = 0;
        f = cap_fd_get(p, fd, need, &err);
        if (!f) {
            return err;
        }
    }
    return mm_mmap(p->group->mm, addr, len, prot, flags, f, offset);
}

static char hostname[65] = "vos-rv64";

static long sys_sethostname(vaddr_t name_va, size_t len)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    char name[65] = {0};
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    if (len > 64) {
        return -EINVAL;
    }
    if (!copy_from_user(proc_current()->root_pt, name, name_va, len)) {
        return -EFAULT;
    }
    memcpy(hostname, name, sizeof(hostname));
    return 0;
}

static long sys_uname(vaddr_t buf_va)
{
    struct {
        char sysname[65];
        char nodename[65];
        char release[65];
        char version[65];
        char machine[65];
        char domainname[65];
    } uts;
    memset(&uts, 0, sizeof(uts));
    strcpy(uts.sysname, "vOS");
    strcpy(uts.nodename, hostname);
    strcpy(uts.release, VOS_RELEASE);
    strcpy(uts.version, VOS_VERSION);
    strcpy(uts.machine, ARCH_NAME);
    strcpy(uts.domainname, "local");
    if (!copy_to_user(proc_current()->root_pt, buf_va, &uts, sizeof(uts))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_futex(struct trap_frame *f)
{
    vaddr_t uaddr = arch_syscall_arg(f, 0);
    int op = (int)arch_syscall_arg(f, 1);
    uint32_t val = (uint32_t)arch_syscall_arg(f, 2);
    vaddr_t timeout_va = arch_syscall_arg(f, 3);

    switch (op & FUTEX_CMD_MASK) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET: {
        uint64_t deadline = 0;
        if (timeout_va != 0) {
            uint64_t ns = 0;
            int err = read_timespec(timeout_va, &ns);
            if (err != 0) {
                return err;
            }
            bool realtime = (op & FUTEX_CMD_MASK) == FUTEX_WAIT_BITSET && (op & FUTEX_CLOCK_REALTIME);
            deadline = (op & FUTEX_CMD_MASK) == FUTEX_WAIT ? deadline_after(ns)
                     : clock_deadline(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, ns);
            proc_current()->wake_realtime = realtime ? ns : 0;
        }
        long ret = proc_futex_wait(uaddr, val, deadline);
        proc_current()->wake_realtime = 0;
        return ret != -EINTR ? ret : deadline ? -ERESTARTNOHAND : -ERESTARTSYS;
    }
    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET:
        return proc_futex_wake(uaddr, (int)val);
    case FUTEX_CMP_REQUEUE: {
        uint32_t cur = 0;
        if (!copy_from_user(proc_current()->root_pt, &cur, uaddr, sizeof(cur))) {
            return -EFAULT;
        }
        if (cur != (uint32_t)arch_syscall_arg(f, 5)) {
            return -EAGAIN;
        }
        return proc_futex_requeue(uaddr, arch_syscall_arg(f, 4), (int)val, (int)arch_syscall_arg(f, 3));
    }
    case FUTEX_REQUEUE:
        return proc_futex_requeue(uaddr, arch_syscall_arg(f, 4), (int)val, (int)arch_syscall_arg(f, 3));
    case FUTEX_LOCK_PI: {
        uint64_t deadline = 0;
        if (timeout_va != 0) {
            uint64_t ns = 0;
            int err = read_timespec(timeout_va, &ns);
            if (err != 0) {
                return err;
            }
            deadline = clock_deadline(CLOCK_REALTIME, ns);
            proc_current()->wake_realtime = ns;
        }
        long ret = proc_futex_lock_pi(uaddr, deadline, false);
        proc_current()->wake_realtime = 0;
        return ret;
    }
    case FUTEX_TRYLOCK_PI:
        return proc_futex_lock_pi(uaddr, 0, true);
    case FUTEX_UNLOCK_PI:
        return proc_futex_unlock_pi(uaddr);
    default:
        return -ENOSYS;
    }
}

// The kernel's struct sigaction. Where it has sa_restorer, handlers still return through the
// kernel's own trampoline at USER_SIGTRAMP_VA, which does the same thing.
struct linux_rt_sigaction {
    uint64_t handler;
    uint64_t flags;
#ifdef ARCH_SA_RESTORER
    uint64_t restorer;
#endif
    uint64_t mask;
#ifndef ARCH_SA_RESTORER
    uint64_t unused; // Room musl's k_sigaction leaves without sa_restorer
#endif
};

static long sys_rt_sigaction(int sig, vaddr_t act_va, vaddr_t oldact_va)
{
    if (sig <= 0 || sig >= NSIG || ((sig == SIGKILL || sig == SIGSTOP) && act_va != 0)) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    struct linux_rt_sigaction act;
    if (act_va != 0 && !copy_from_user(p->root_pt, &act, act_va, sizeof(act))) {
        return -EFAULT;
    }
    spin_lock(&g->lock);
    struct proc_sigaction prev = g->sigactions[sig];
    if (act_va != 0) {
        g->sigactions[sig] = (struct proc_sigaction){.handler = act.handler, .flags = act.flags, .mask = act.mask};
    }
    spin_unlock(&g->lock);
    if (act_va != 0) {
        signal_ignore_pending(g, sig);
    }
    struct linux_rt_sigaction old = {.handler = prev.handler, .flags = prev.flags, .mask = prev.mask};
    if (oldact_va != 0 && !copy_to_user(p->root_pt, oldact_va, &old, sizeof(old))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_rt_sigprocmask(int how, vaddr_t set_va, vaddr_t oldset_va)
{
    struct process *p = proc_current();
    if (oldset_va != 0) {
        if (!copy_to_user(p->root_pt, oldset_va, &p->sig_mask, sizeof(p->sig_mask))) {
            return -EFAULT;
        }
    }
    if (set_va != 0) {
        uint64_t set = 0;
        if (!copy_from_user(p->root_pt, &set, set_va, sizeof(set))) {
            return -EFAULT;
        }
        set &= ~SIG_UNMASKABLE;
        if (how == SIG_BLOCK) {
            p->sig_mask |= set;
        } else if (how == SIG_UNBLOCK) {
            p->sig_mask &= ~set;
        } else if (how == SIG_SETMASK) {
            p->sig_mask = set;
        } else {
            return -EINVAL;
        }
    }
    return 0;
}

static long sys_rt_sigsuspend(vaddr_t mask_va)
{
    uint64_t mask = 0;
    if (!copy_from_user(proc_current()->root_pt, &mask, mask_va, sizeof(mask))) {
        return -EFAULT;
    }
    set_temporary_mask(mask);
    while (proc_sleep(&proc_current()->sig_mask, NULL, 0, true) == 0) {
    }
    return -ERESTARTNOHAND;
}

static long sys_rt_sigtimedwait(vaddr_t set_va, vaddr_t info_va, vaddr_t tmo_va)
{
    paddr_t pt = proc_current()->root_pt;
    uint64_t set = 0;
    if (!copy_from_user(pt, &set, set_va, sizeof(set))) {
        return -EFAULT;
    }
    uint64_t deadline = 0;
    if (tmo_va != 0) {
        uint64_t ns = 0;
        int err = read_timespec(tmo_va, &ns);
        if (err != 0) {
            return err;
        }
        deadline = ns == 0 ? 1 : deadline_after(ns);
    }
    struct ksiginfo info;
    long sig = proc_sigtimedwait(set, deadline, &info);
    if (sig > 0 && info_va != 0) {
        uint32_t out[32];
        siginfo_to_user(out, (int)sig, &info);
        if (!copy_to_user(pt, info_va, out, sizeof(out))) {
            return -EFAULT;
        }
    }
    return sig;
}

static long sys_rt_sigqueueinfo(int tgid, int tid, int sig, vaddr_t info_va)
{
    uint32_t in[32];
    struct ksiginfo info;
    if (!copy_from_user(proc_current()->root_pt, in, info_va, sizeof(in))) {
        return -EFAULT;
    }
    siginfo_from_user(&info, in);
    return proc_sigqueue(tgid, tid, sig, &info);
}

static long sys_sigaltstack(struct trap_frame *f, vaddr_t new_va, vaddr_t old_va)
{
    struct {
        uint64_t sp;
        int32_t flags;
        uint32_t pad;
        uint64_t size;
    } ss;
    struct process *p = proc_current();
    vaddr_t sp = arch_user_sp(f);
    bool active = p->altstack_size != 0 && sp > p->altstack_sp && sp - p->altstack_sp <= p->altstack_size;
    if (old_va != 0) {
        memset(&ss, 0, sizeof(ss));
        ss.sp = p->altstack_sp;
        ss.size = p->altstack_size;
        ss.flags = p->altstack_size == 0 ? SS_DISABLE : active ? SS_ONSTACK : 0;
        if (!copy_to_user(p->root_pt, old_va, &ss, sizeof(ss))) {
            return -EFAULT;
        }
    }
    if (new_va != 0) {
        if (!copy_from_user(p->root_pt, &ss, new_va, sizeof(ss))) {
            return -EFAULT;
        }
        if (active) {
            return -EPERM;
        }
        if (ss.flags & SS_DISABLE) {
            ss.sp = ss.size = 0;
        } else if (ss.size < 2048) {
            return -ENOMEM;
        }
        p->altstack_sp = ss.sp;
        p->altstack_size = ss.size;
    }
    return 0;
}

#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1

static long sys_getrusage(int who, vaddr_t ru_va)
{
    struct process *p = proc_current();
    const struct proc_group *g = p->group;
    if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN && who != RUSAGE_THREAD) {
        return -EINVAL;
    }
    uint64_t ut = who == RUSAGE_CHILDREN ? g->cutime : who == RUSAGE_THREAD ? p->utime : g->utime;
    uint64_t st = who == RUSAGE_CHILDREN ? g->cstime : who == RUSAGE_THREAD ? p->stime : g->stime;
    ut = arch_ticks_to_ns(ut) / 1000;
    st = arch_ticks_to_ns(st) / 1000;
    int64_t ru[18] = {
        (int64_t)(ut / 1000000UL), (int64_t)(ut % 1000000UL),
        (int64_t)(st / 1000000UL), (int64_t)(st % 1000000UL),
    };
    uint64_t minflt = 0, peak = 0;
    if (who == RUSAGE_CHILDREN) {
        minflt = g->cminflt;
        peak = g->cmaxrss_pages;
        ru[16] = (int64_t)g->cnvcsw;
        ru[17] = (int64_t)g->cnivcsw;
    } else {
        mm_fault_stats(g->mm, &minflt, &peak);
        if (who == RUSAGE_SELF) {
            minflt += g->minflt;
        }
        peak = peak > g->maxrss_pages ? peak : g->maxrss_pages;
        ru[16] = (int64_t)(who == RUSAGE_THREAD ? p->nvcsw : g->nvcsw);
        ru[17] = (int64_t)(who == RUSAGE_THREAD ? p->nivcsw : g->nivcsw);
    }
    ru[4] = (int64_t)(peak * (PAGE_SIZE / 1024)); // ru_maxrss in KiB
    ru[8] = (int64_t)minflt;                      // ru_minflt; vOS counts no major faults
    return copy_to_user(p->root_pt, ru_va, ru, sizeof(ru)) ? 0 : -EFAULT;
}

static long sys_times(vaddr_t tms_va)
{
    const struct proc_group *g = proc_current()->group;
    uint64_t t[4] = {g->utime, g->stime, g->cutime, g->cstime};
    for (int i = 0; i < 4; i++) {
        t[i] /= ARCH_TICK_INTERVAL;
    }
    if (tms_va != 0 && !copy_to_user(proc_current()->root_pt, tms_va, t, sizeof(t))) {
        return -EFAULT;
    }
    return (long)timer_ticks();
}

static long sys_sysinfo(vaddr_t info_va)
{
    struct {
        int64_t uptime;
        uint64_t loads[3];
        uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
        uint16_t procs, pad;
        uint32_t pad2;
        uint64_t totalhigh, freehigh;
        uint32_t mem_unit, pad3;
    } si;
    memset(&si, 0, sizeof(si));
    struct sched_info sched;
    sched_get_info(&sched);
    si.uptime = (int64_t)(timer_ticks() / 100);
    memcpy(si.loads, sched.load, sizeof(si.loads));
    si.totalram = pmm_total_pages() * PAGE_SIZE;
    si.freeram = pmm_free_pages() * PAGE_SIZE;
    si.procs = (uint16_t)sched.total;
    si.mem_unit = 1;
    return copy_to_user(proc_current()->root_pt, info_va, &si, sizeof(si)) ? 0 : -EFAULT;
}

static long sys_reboot(uint32_t magic, uint32_t cmd)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    if (magic != 0xfee1deadU) {
        return -EINVAL;
    }
    switch (cmd) {
    case 0x01234567U: // LINUX_REBOOT_CMD_RESTART
        vfs_sync_all();
        arch_system_reset(true);
    case 0xcdef0123U: // LINUX_REBOOT_CMD_HALT
    case 0x4321fedcU: // LINUX_REBOOT_CMD_POWER_OFF
        vfs_sync_all();
        arch_system_reset(false);
    case 0x89abcdefU: // Ctrl-Alt-Del configuration
    case 0:
        return 0;
    default:
        return -EINVAL;
    }
}

// membarrier(2) commands (Linux values). There is no rseq, so its commands are not offered.
enum {
    MEMBARRIER_CMD_QUERY = 0,
    MEMBARRIER_CMD_GLOBAL = 1 << 0,
    MEMBARRIER_CMD_GLOBAL_EXPEDITED = 1 << 1,
    MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED = 1 << 2,
    MEMBARRIER_CMD_PRIVATE_EXPEDITED = 1 << 3,
    MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED = 1 << 4,
    MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE = 1 << 5,
    MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE = 1 << 6,
    MEMBARRIER_CMD_GET_REGISTRATIONS = 1 << 9,
};

#define MEMBARRIER_SUPPORTED                                                                      \
    (MEMBARRIER_CMD_GLOBAL | MEMBARRIER_CMD_GLOBAL_EXPEDITED | MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED | \
     MEMBARRIER_CMD_PRIVATE_EXPEDITED | MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED |                 \
     MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE | MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE | \
     MEMBARRIER_CMD_GET_REGISTRATIONS)

// Every barrier interrupts all other harts, which covers what each command promises: the
// private ones (threads of this process), the global ones (all processes), and SYNC_CORE (the
// interrupted harts also synchronize their instruction fetch).
static long sys_membarrier(int cmd, unsigned flags)
{
    struct proc_group *g = proc_current()->group;
    if (flags != 0) {
        return -EINVAL;
    }
    switch (cmd) {
    case MEMBARRIER_CMD_QUERY:
        return MEMBARRIER_SUPPORTED;
    case MEMBARRIER_CMD_GET_REGISTRATIONS:
        return __atomic_load_n(&g->membarrier_registered, __ATOMIC_RELAXED);
    case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
    case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
    case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
        __atomic_fetch_or(&g->membarrier_registered, (uint32_t)cmd, __ATOMIC_RELAXED);
        return 0;
    case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
    case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
        // The matching registration comes right after each command.
        if (!(__atomic_load_n(&g->membarrier_registered, __ATOMIC_RELAXED) & ((uint32_t)cmd << 1))) {
            return -EPERM;
        }
        smp_barrier_all();
        return 0;
    case MEMBARRIER_CMD_GLOBAL:
    case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
        smp_barrier_all();
        return 0;
    default:
        return -EINVAL;
    }
}

static long sys_prlimit64(int pid, int resource, vaddr_t new_va, vaddr_t old_va)
{
    struct process *cur = proc_current();
    if (pid != 0 && pid != cur->tgid) {
        return -EPERM; // Only the calling process for now
    }
    uint64_t lim[2] = {~0UL, ~0UL};
    if (resource == 7) { // RLIMIT_NOFILE
        uint64_t new_lim[2];
        if (new_va && !copy_from_user(cur->root_pt, new_lim, new_va, sizeof(new_lim))) {
            return -EFAULT;
        }
        int err = proc_nofile_limit(new_va ? new_lim : NULL, lim);
        if (err) {
            return err;
        }
        if (old_va != 0 && !copy_to_user(cur->root_pt, old_va, lim, sizeof(lim))) {
            return -EFAULT;
        }
        return 0;
    }
    if (resource == 2 || resource == 9) { // RLIMIT_DATA or RLIMIT_AS
        uint64_t new_lim[2];
        if (new_va && !copy_from_user(cur->root_pt, new_lim, new_va, sizeof(new_lim))) {
            return -EFAULT;
        }
        int err = mm_rlimit(cur->group->mm, resource, new_va ? new_lim : NULL, lim, cur->group->euid == 0);
        if (err) {
            return err;
        }
        if (old_va != 0 && !copy_to_user(cur->root_pt, old_va, lim, sizeof(lim))) {
            return -EFAULT;
        }
        return 0;
    }
    // The rest are kept in the process group's table (some are only kept, see proc.h)
    uint64_t new_lim[2];
    if (new_va && !copy_from_user(cur->root_pt, new_lim, new_va, sizeof(new_lim))) {
        return -EFAULT;
    }
    int err = proc_rlimit(cur->group, resource, new_va ? new_lim : NULL, lim);
    if (err) {
        return err;
    }
    if (old_va != 0 && !copy_to_user(cur->root_pt, old_va, lim, sizeof(lim))) {
        return -EFAULT;
    }
    return 0;
}

// prctl(2): the process name, and a few settings that programs set without depending on them.
#define PR_SET_PDEATHSIG 1
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define PR_SVE_SET_VL 50 // Every thread has the one vector length the kernel picked at boot
#define PR_SVE_GET_VL 51
#define PR_VOS_SET_OOM_PROTECTED 0x564f0001 // vOS: never choose this process as an OOM victim (root)
#define PR_VOS_GET_OOM_PROTECTED 0x564f0002

static long sys_prctl(int option, uint64_t arg2)
{
    struct process *p = proc_current();
    char name[16];
    switch (option) {
    case PR_SET_NAME:
        if (!copy_from_user(p->root_pt, name, (vaddr_t)arg2, sizeof(name))) {
            return -EFAULT; // Linux also reads a fixed 16 bytes
        }
        name[sizeof(name) - 1] = '\0';
        proc_set_comm(p, name);
        return 0;
    case PR_GET_NAME:
        proc_get_comm(p, name);
        return copy_to_user(p->root_pt, (vaddr_t)arg2, name, sizeof(name)) ? 0 : -EFAULT;
    case PR_SET_PDEATHSIG: // Accepted but never delivered
        return arg2 < NSIG ? 0 : -EINVAL;
    case PR_GET_DUMPABLE:
        return 1;
    case PR_SVE_GET_VL:
        return arch_sve_vl() != 0 ? (long)arch_sve_vl() : -EINVAL;
    case PR_SVE_SET_VL:
        return arch_sve_vl() != 0 && (arg2 & 0xffff) == arch_sve_vl() ? (long)arch_sve_vl() : -EINVAL;
    case PR_SET_DUMPABLE: // There are no core dumps
        return arg2 <= 1 ? 0 : -EINVAL;
    case PR_VOS_SET_OOM_PROTECTED:
        if (arg2 > 1) {
            return -EINVAL;
        }
        if (p->group->euid != 0) {
            return -EPERM;
        }
        p->group->oom_protected = arg2 != 0;
        return 0;
    case PR_VOS_GET_OOM_PROTECTED:
        return p->group->oom_protected ? 1 : 0;
    default:
        return -EINVAL;
    }
}

static long sys_vos_spawn_common(vaddr_t path_va, vaddr_t argv_va, vaddr_t envp_va)
{
    if (in_cap_mode()) {
        return -ECAPMODE;
    }
    struct exec_args a;
    long ret = get_exec_args(&a, path_va, argv_va, envp_va);
    if (ret == 0) {
        ret = proc_spawn_path_env(a.path, a.argc, a.argc > 0 ? a.argv : NULL, a.envc, a.envp);
        free_exec_args(&a);
    }
    return ret;
}

static long sys_wait4(int pid, vaddr_t wstatus_va, int options, vaddr_t ru_va)
{
    int wstatus = 0;
    long child = proc_wait(pid, (options & (WNOHANG | WUNTRACED | WCONTINUED)) | WEXITED, &wstatus, NULL);
    if (child > 0 && wstatus_va != 0 &&
        !copy_to_user(proc_current()->root_pt, wstatus_va, &wstatus, sizeof(wstatus))) {
        return -EFAULT;
    }
    if (child > 0 && ru_va != 0) {
        long err = sys_getrusage(-1, ru_va);
        return err != 0 ? err : child;
    }
    return child;
}

static long sys_waitid(int idtype, int id, vaddr_t info_va, int options)
{
    int target = idtype == 0 ? -1 : idtype == 1 ? id : idtype == 2 ? -id : -2;
    if (idtype < 0 || idtype > 2 || !(options & (WEXITED | WUNTRACED | WCONTINUED))) {
        return -EINVAL;
    }
    int wstatus = 0;
    struct ksiginfo info = {0};
    long child = proc_wait(target, options, &wstatus, &info);
    if (child < 0) {
        return child;
    }
    if (info_va != 0) {
        uint32_t out[32];
        siginfo_to_user(out, child > 0 ? SIGCHLD : 0, &info);
        if (!copy_to_user(proc_current()->root_pt, info_va, out, sizeof(out))) {
            return -EFAULT;
        }
    }
    return 0;
}

// ===== io_uring =====

long io_uring_do_op(const struct io_uring_sqe *s)
{
    bool at_pos = s->off == (uint64_t)-1; // The file position (IORING_FEAT_RW_CUR_POS)
    switch (s->opcode) {
    case IORING_OP_NOP:
        return 0;
    case IORING_OP_READ:
        return at_pos ? sys_read(s->fd, s->addr, s->len) : sys_pread64(s->fd, s->addr, s->len, (int64_t)s->off);
    case IORING_OP_WRITE:
        return at_pos ? sys_write(s->fd, s->addr, s->len) : sys_pwrite64(s->fd, s->addr, s->len, (int64_t)s->off);
    case IORING_OP_READV:
    case IORING_OP_WRITEV: {
        bool rd = s->opcode == IORING_OP_READV;
        if (at_pos) {
            return rd ? sys_readv(s->fd, s->addr, (int)s->len) : sys_writev(s->fd, s->addr, (int)s->len);
        }
        if (s->len > 1024) {
            return -EINVAL;
        }
        long total = 0;
        for (uint32_t i = 0; i < s->len; i++) {
            struct iovec iov;
            if (!copy_from_user(proc_current()->root_pt, &iov, s->addr + i * sizeof(iov), sizeof(iov))) {
                return total ? total : -EFAULT;
            }
            proc_release_held();
            int64_t at = (int64_t)s->off + total;
            long n = rd ? sys_pread64(s->fd, iov.iov_base, iov.iov_len, at)
                        : sys_pwrite64(s->fd, iov.iov_base, iov.iov_len, at);
            if (n < 0) {
                return total ? total : n;
            }
            total += n;
            if ((uint64_t)n < iov.iov_len) {
                break;
            }
        }
        return total;
    }
    case IORING_OP_FSYNC: {
        int err = 0;
        struct file *file = cap_fd_get(proc_current(), s->fd, CAP_FSYNC, &err);
        return file ? vfs_fsync(file->vnode) : err;
    }
    case IORING_OP_OPENAT:
        return sys_openat(s->fd, s->addr, (int)s->op_flags, s->len);
    case IORING_OP_CLOSE:
        return sys_close(s->fd);
    case IORING_OP_ACCEPT:
        return sys_accept(s->fd, s->addr, s->off, (int)s->op_flags);
    case IORING_OP_RECV:
        return sys_recvfrom(s->fd, s->addr, s->len, (int)s->op_flags, 0, 0);
    case IORING_OP_SEND:
        return sys_sendto(s->fd, s->addr, s->len, (int)s->op_flags, 0, 0);
    default:
        return -EINVAL;
    }
}

void syscall_dispatch(struct trap_frame *f)
{
    long sysno = arch_syscall_nr(f);
    const uint64_t a0 = arch_syscall_arg(f, 0), a1 = arch_syscall_arg(f, 1), a2 = arch_syscall_arg(f, 2);
    const uint64_t a3 = arch_syscall_arg(f, 3), a4 = arch_syscall_arg(f, 4), a5 = arch_syscall_arg(f, 5);
    long ret = -ENOSYS;
    TRACE(TRACE_SYSCALL, sysno, a0, 0);

    switch (sysno) {
    case SYS_getcwd:
        ret = sys_getcwd((vaddr_t)a0, (size_t)a1);
        break;
    case SYS_dup:
        ret = sys_dup((int)a0);
        break;
    case SYS_dup3:
        ret = sys_dup3((int)a0, (int)a1, (int)a2);
        break;
    case SYS_fcntl:
        ret = sys_fcntl((int)a0, (int)a1, a2);
        break;
    case SYS_ioctl:
        ret = sys_ioctl((int)a0, (unsigned long)a1, (vaddr_t)a2);
        break;
    case SYS_mkdirat:
        ret = sys_mkdirat((int)a0, (vaddr_t)a1, (uint32_t)a2);
        break;
    case SYS_unlinkat:
        ret = sys_unlinkat((int)a0, (vaddr_t)a1, (int)a2);
        break;
    case SYS_renameat:
    case SYS_renameat2:
        ret = sys_renameat2((int)a0, (vaddr_t)a1, (int)a2, (vaddr_t)a3,
                            sysno == SYS_renameat2 ? (uint32_t)a4 : 0);
        break;
    case SYS_statfs:
        ret = sys_statfs((vaddr_t)a0, (vaddr_t)a1);
        break;
    case SYS_fstatfs:
        ret = sys_fstatfs((int)a0, (vaddr_t)a1);
        break;
    case SYS_mknodat:
        ret = sys_mknodat((int)a0, (vaddr_t)a1, (uint32_t)a2, a3);
        break;
    case SYS_symlinkat:
        ret = sys_symlinkat((vaddr_t)a0, (int)a1, (vaddr_t)a2);
        break;
    case SYS_linkat:
        ret = sys_linkat((int)a0, (vaddr_t)a1, (int)a2, (vaddr_t)a3, (int)a4);
        break;
    case SYS_fchdir:
        ret = sys_fchdir((int)a0);
        break;
    case SYS_flock: {
        int err = 0;
        struct file *file = cap_fd_get(proc_current(), (int)a0, CAP_FLOCK, &err);
        ret = file ? lock_flock(file, (int)a1) : err;
        break;
    }
    case SYS_fchmod: {
        struct vattr attr = {.set_mode = true, .mode = (uint32_t)a1};
        ret = set_attr_at((int)a0, 0, 0, &attr, false);
        break;
    }
    case SYS_fchmodat: {
        struct vattr attr = {.set_mode = true, .mode = (uint32_t)a2};
        ret = a1 ? set_attr_at((int)a0, (vaddr_t)a1, 0, &attr, false) : -EFAULT;
        break;
    }
    case SYS_fchmodat2:
        ret = sys_fchmodat2((int)a0, (vaddr_t)a1, (uint32_t)a2, (int)a3);
        break;
    case SYS_fchown:
        ret = sys_chown((int)a0, 0, (uint32_t)a1, (uint32_t)a2, 0);
        break;
    case SYS_fchownat:
        ret = a1 ? sys_chown((int)a0, (vaddr_t)a1, (uint32_t)a2, (uint32_t)a3, (int)a4)
                    : -EFAULT;
        break;
    case SYS_utimensat:
        ret = sys_utimensat((int)a0, (vaddr_t)a1, (vaddr_t)a2, (int)a3);
        break;
    case SYS_truncate:
        ret = sys_truncate((vaddr_t)a0, (int64_t)a1);
        break;
    case SYS_ftruncate:
        ret = sys_ftruncate((int)a0, (int64_t)a1);
        break;
    case SYS_fallocate:
        ret = sys_fallocate((int)a0, (int)a1, (int64_t)a2, (int64_t)a3);
        break;
    case SYS_fadvise64:
        ret = sys_fadvise64((int)a0, (int64_t)a1, (int64_t)a2, (int)a3);
        break;
    case SYS_faccessat:
    case SYS_faccessat2:
        ret = sys_faccessat((int)a0, (vaddr_t)a1, (int)a2,
                            sysno == SYS_faccessat2 ? (int)a3 : 0);
        break;
    case SYS_chdir:
        ret = sys_chdir((vaddr_t)a0);
        break;
    case SYS_fsync:
    case SYS_fdatasync:
    {
        int err = 0;
        struct file *file = cap_fd_get(proc_current(), (int)a0, CAP_FSYNC, &err);
        ret = file ? vfs_fsync(file->vnode) : err;
    }
        break;
    case SYS_sync:
        vfs_sync_all();
        ret = 0;
        break;
    case SYS_openat:
        ret = sys_openat((int)a0, (vaddr_t)a1, (int)a2, (uint32_t)a3);
        break;
    case SYS_io_uring_setup:
        ret = sys_io_uring_setup((uint32_t)a0, (vaddr_t)a1);
        break;
    case SYS_io_uring_enter:
        ret = 0;
        if (a4 != 0) { // A signal mask for the wait, as for ppoll()
            uint64_t mask = 0;
            if (a5 != sizeof(mask)) {
                ret = -EINVAL;
            } else if (!copy_from_user(proc_current()->root_pt, &mask, (vaddr_t)a4, sizeof(mask))) {
                ret = -EFAULT;
            } else {
                set_temporary_mask(mask);
            }
        }
        if (ret == 0) {
            ret = sys_io_uring_enter((int)a0, (uint32_t)a1, (uint32_t)a2, (uint32_t)a3);
        }
        break;
    case SYS_io_uring_register:
        ret = -EINVAL; // No registered files or buffers
        break;
    case SYS_close:
        ret = sys_close((int)a0);
        break;
    case SYS_pipe2:
        ret = sys_pipe2((vaddr_t)a0, (int)a1);
        break;
    case SYS_memfd_create:
        ret = sys_memfd_create((vaddr_t)a0, (unsigned int)a1);
        break;
    case SYS_getdents64:
        ret = sys_getdents64((int)a0, (vaddr_t)a1, (size_t)a2);
        break;
    case SYS_lseek:
        ret = sys_lseek((int)a0, (int64_t)a1, (int)a2);
        break;
    case SYS_read:
        ret = sys_read((int)a0, (vaddr_t)a1, (size_t)a2);
        break;
    case SYS_write:
        ret = sys_write((int)a0, (vaddr_t)a1, (size_t)a2);
        break;
    case SYS_readv:
        ret = sys_readv((int)a0, (vaddr_t)a1, (int)a2);
        break;
    case SYS_writev:
        ret = sys_writev((int)a0, (vaddr_t)a1, (int)a2);
        break;
    case SYS_pread64:
        ret = sys_pread64((int)a0, (vaddr_t)a1, (size_t)a2, (int64_t)a3);
        break;
    case SYS_pwrite64:
        ret = sys_pwrite64((int)a0, (vaddr_t)a1, (size_t)a2, (int64_t)a3);
        break;
    case SYS_preadv:
        ret = preadv_pwritev((int)a0, (vaddr_t)a1, (int)a2, (int64_t)a3, 0, false, false);
        break;
    case SYS_pwritev:
        ret = preadv_pwritev((int)a0, (vaddr_t)a1, (int)a2, (int64_t)a3, 0, true, false);
        break;
    case SYS_preadv2:
        ret = preadv_pwritev((int)a0, (vaddr_t)a1, (int)a2, (int64_t)a3, (int)a5, false, true);
        break;
    case SYS_pwritev2:
        ret = preadv_pwritev((int)a0, (vaddr_t)a1, (int)a2, (int64_t)a3, (int)a5, true, true);
        break;
    case SYS_pselect6: {
        const vaddr_t sets[3] = {a1, a2, a3};
        ret = sys_pselect6((int)a0, sets, (vaddr_t)a4, (vaddr_t)a5);
        break;
    }
    case SYS_mq_open:
    case SYS_mq_unlink: {
        if (in_cap_mode()) {
            ret = -ECAPMODE;
            break;
        }
        char *name = NULL;
        ret = get_path((vaddr_t)a0, &name);
        if (ret == 0) {
            ret = sysno == SYS_mq_open ? mq_open_kernel(name, (int)a1, (uint32_t)a2, (vaddr_t)a3)
                                       : mq_unlink_kernel(name);
            kfree(name);
        }
        break;
    }
    case SYS_mq_timedsend:
        ret = mq_timedsend_kernel((int)a0, (vaddr_t)a1, (size_t)a2, (unsigned)a3, (vaddr_t)a4);
        break;
    case SYS_mq_timedreceive:
        ret = mq_timedreceive_kernel((int)a0, (vaddr_t)a1, (size_t)a2, (vaddr_t)a3, (vaddr_t)a4);
        break;
    case SYS_mq_notify:
        ret = mq_notify_kernel((int)a0, (vaddr_t)a1);
        break;
    case SYS_mq_getsetattr:
        ret = mq_getsetattr_kernel((int)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_shmget:
        ret = in_cap_mode() ? -ECAPMODE : ipc_shmget((int32_t)a0, (size_t)a1, (int)a2);
        break;
    case SYS_shmat:
        ret = ipc_shmat((int)a0, (vaddr_t)a1, (int)a2);
        break;
    case SYS_shmdt:
        ret = ipc_shmdt((vaddr_t)a0);
        break;
    case SYS_shmctl:
        ret = ipc_shmctl((int)a0, (int)a1, (vaddr_t)a2);
        break;
    case SYS_msgget:
        ret = in_cap_mode() ? -ECAPMODE : ipc_msgget((int32_t)a0, (int)a1);
        break;
    case SYS_msgsnd:
        ret = ipc_msgsnd((int)a0, (vaddr_t)a1, (size_t)a2, (int)a3);
        break;
    case SYS_msgrcv:
        ret = ipc_msgrcv((int)a0, (vaddr_t)a1, (size_t)a2, (int64_t)a3, (int)a4);
        break;
    case SYS_msgctl:
        ret = ipc_msgctl((int)a0, (int)a1, (vaddr_t)a2);
        break;
    case SYS_semget:
        ret = in_cap_mode() ? -ECAPMODE : ipc_semget((int32_t)a0, (int)a1, (int)a2);
        break;
    case SYS_semop:
        ret = ipc_semtimedop((int)a0, (vaddr_t)a1, (size_t)a2, 0);
        break;
    case SYS_semtimedop:
        ret = ipc_semtimedop((int)a0, (vaddr_t)a1, (size_t)a2, (vaddr_t)a3);
        break;
    case SYS_semctl:
        ret = ipc_semctl((int)a0, (int)a1, (int)a2, a3);
        break;
    case SYS_mount:
        ret = sys_mount((vaddr_t)a0, (vaddr_t)a1, (vaddr_t)a2, (unsigned long)a3, (vaddr_t)a4);
        break;
    case SYS_umount2:
        ret = sys_umount2((vaddr_t)a0, (int)a1);
        break;
    case SYS_pivot_root:
        ret = -EINVAL; // vOS has one mount namespace, whose root stays
        break;
    case SYS_chroot:
        ret = sys_chroot((vaddr_t)a0);
        break;
    case SYS_inotify_init1:
        ret = inotify_init1((int)a0);
        break;
    case SYS_inotify_add_watch:
        ret = sys_inotify_add_watch((int)a0, (vaddr_t)a1, (uint32_t)a2);
        break;
    case SYS_inotify_rm_watch:
        ret = sys_inotify_rm_watch((int)a0, (int)a1);
        break;
    case SYS_splice:
        ret = sys_splice((int)a0, (vaddr_t)a1, (int)a2, (vaddr_t)a3, (size_t)a4, (unsigned)a5);
        break;
    case SYS_copy_file_range:
        ret = sys_copy_file_range((int)a0, (vaddr_t)a1, (int)a2, (vaddr_t)a3, (size_t)a4,
                                  (unsigned)a5);
        break;
    case SYS_sendfile:
        ret = sys_sendfile((int)a0, (int)a1, (vaddr_t)a2, (size_t)a3);
        break;
    case SYS_epoll_create1:
        ret = sys_epoll_create1((int)a0);
        break;
    case SYS_epoll_ctl:
        ret = sys_epoll_ctl((int)a0, (int)a1, (int)a2, (vaddr_t)a3);
        break;
    case SYS_epoll_pwait:
        ret = epoll_wait_common((int)a0, (vaddr_t)a1, (int)a2,
                                (int)a3 < 0 ? -1 : (int64_t)(int)a3 * 1000000, (vaddr_t)a4,
                                (size_t)a5);
        break;
    case SYS_epoll_pwait2:
        ret = sys_epoll_pwait2((int)a0, (vaddr_t)a1, (int)a2, (vaddr_t)a3, (vaddr_t)a4,
                               (size_t)a5);
        break;
    case SYS_ppoll:
        ret = sys_ppoll((vaddr_t)a0, (size_t)a1, (vaddr_t)a2, (vaddr_t)a3);
        break;
    case SYS_readlinkat:
        ret = sys_readlinkat((int)a0, (vaddr_t)a1, (vaddr_t)a2, (size_t)a3);
        break;
    case SYS_newfstatat:
        ret = sys_newfstatat((int)a0, (vaddr_t)a1, (vaddr_t)a2, (int)a3);
        break;
    case SYS_fstat:
        ret = sys_fstat((int)a0, (vaddr_t)a1);
        break;
    case SYS_exit:
        proc_exit_thread(((int)a0 & 0xff) << 8);
        break;
    case SYS_exit_group:
        proc_exit_group(((int)a0 & 0xff) << 8);
        break;
    case SYS_set_tid_address:
        proc_current()->clear_child_tid = (vaddr_t)a0;
        ret = (long)proc_current()->pid;
        break;
    case SYS_futex:
        ret = sys_futex(f);
        break;
    case SYS_set_robust_list:
        if (a1 != 24) {
            ret = -EINVAL;
        } else {
            proc_current()->robust_list = (vaddr_t)a0;
            ret = 0;
        }
        break;
    case SYS_get_robust_list: {
        struct process *cur = proc_current();
        if ((int)a0 != 0 && (int)a0 != cur->pid) {
            ret = -EPERM;
        } else {
            uint64_t head = cur->robust_list;
            uint64_t len = 24;
            ret = copy_to_user(cur->root_pt, (vaddr_t)a1, &head, sizeof(head)) &&
                  copy_to_user(cur->root_pt, (vaddr_t)a2, &len, sizeof(len)) ? 0 : -EFAULT;
        }
        break;
    }
    case SYS_nanosleep:
        ret = sys_clock_nanosleep(1, 0, (vaddr_t)a0, (vaddr_t)a1);
        break;
    case SYS_clock_gettime:
        ret = sys_clock_gettime((int)a0, (vaddr_t)a1);
        break;
    case SYS_clock_settime:
        ret = sys_clock_settime((int)a0, (vaddr_t)a1);
        break;
    case SYS_clock_getres:
        ret = sys_clock_getres((int)a0, (vaddr_t)a1);
        break;
    case SYS_setpriority:
        ret = proc_priority((int)a0, (int)a1, true, (int)a2);
        break;
    case SYS_getpriority:
        ret = proc_priority((int)a0, (int)a1, false, 0);
        break;
    case SYS_reboot:
        ret = sys_reboot((uint32_t)a0, (uint32_t)a2);
        break;
    case SYS_sethostname:
        ret = sys_sethostname((vaddr_t)a0, (size_t)a1);
        break;
    case SYS_sysinfo:
        ret = sys_sysinfo((vaddr_t)a0);
        break;
    case SYS_clock_nanosleep:
        ret = sys_clock_nanosleep((int)a0, (int)a1, (vaddr_t)a2, (vaddr_t)a3);
        break;
    case SYS_getcpu: {
        uint32_t cpu = (uint32_t)smp_hartid(), node = 0;
        paddr_t pt = proc_current()->root_pt;
        ret = (a0 && !copy_to_user(pt, (vaddr_t)a0, &cpu, 4)) ||
              (a1 && !copy_to_user(pt, (vaddr_t)a1, &node, 4)) ? -EFAULT : 0;
        break;
    }
    case SYS_sched_getaffinity:
        ret = sys_sched_getaffinity((int)a0, (size_t)a1, (vaddr_t)a2);
        break;
    case SYS_sched_setaffinity:
        ret = sys_sched_setaffinity((int)a0, (size_t)a1, (vaddr_t)a2);
        break;
    case SYS_sched_setscheduler:
        ret = sys_sched_setscheduler((int)a0, (int)a1, (vaddr_t)a2);
        break;
    case SYS_sched_setparam: {
        int prio = 0;
        ret = !a1 ? -EINVAL : !copy_from_user(proc_current()->root_pt, &prio, (vaddr_t)a1, sizeof(prio)) ? -EFAULT
                                : proc_sched_set((int)a0, -1, prio);
        break;
    }
    case SYS_sched_getscheduler:
        ret = sys_sched_getparam((int)a0, 0, true);
        break;
    case SYS_sched_getparam:
        ret = a1 ? sys_sched_getparam((int)a0, (vaddr_t)a1, false) : -EINVAL;
        break;
    case SYS_sched_get_priority_max:
        ret = a0 == 1 || a0 == 2 ? 99 : (a0 == 0 || a0 == 3 || a0 == 5) ? 0 : -EINVAL;
        break;
    case SYS_sched_get_priority_min:
        ret = a0 == 1 || a0 == 2 ? 1 : (a0 == 0 || a0 == 3 || a0 == 5) ? 0 : -EINVAL;
        break;
    case SYS_sched_rr_get_interval:
        ret = sys_sched_rr_get_interval((int)a0, (vaddr_t)a1);
        break;
    case SYS_sched_setattr:
        ret = sys_sched_setattr((int)a0, (vaddr_t)a1, (unsigned)a2);
        break;
    case SYS_sched_getattr:
        ret = sys_sched_getattr((int)a0, (vaddr_t)a1, (unsigned)a2, (unsigned)a3);
        break;
    case SYS_qos_set:
        ret = proc_qos_set((int)a0, (int)a1);
        break;
    case SYS_qos_get:
        ret = proc_qos_get((int)a0, (int)a1);
        break;
    case SYS_sched_yield:
        proc_sched_yield();
        ret = 0;
        break;
    case SYS_kill: {
        struct process *cur = proc_current();
        int target = (int)a0;
        ret = (in_cap_mode() && target != cur->tgid && target != 0)
              ? -ECAPMODE : proc_send_signal(target, (int)a1);
        break;
    }
    case SYS_tkill: {
        struct process *cur = proc_current();
        int target = (int)a0;
        ret = (in_cap_mode() && target != cur->pid)
              ? -ECAPMODE : proc_send_thread_signal(0, target, (int)a1);
        break;
    }
    case SYS_tgkill: {
        struct process *cur = proc_current();
        int tgid = (int)a0, tid = (int)a1;
        ret = (in_cap_mode() && (tgid != cur->tgid || tid != cur->pid))
              ? -ECAPMODE : proc_send_thread_signal(tgid, tid, (int)a2);
        break;
    }
    case SYS_rt_sigaction:
        ret = sys_rt_sigaction((int)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_rt_sigprocmask:
        ret = sys_rt_sigprocmask((int)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_rt_sigpending: {
        uint64_t pend = proc_sigpending();
        ret = copy_to_user(proc_current()->root_pt, (vaddr_t)a0, &pend, sizeof(pend)) ? 0 : -EFAULT;
        break;
    }
    case SYS_rt_sigsuspend:
        ret = sys_rt_sigsuspend((vaddr_t)a0);
        break;
    case SYS_rt_sigtimedwait:
        ret = sys_rt_sigtimedwait((vaddr_t)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_rt_sigqueueinfo:
        ret = sys_rt_sigqueueinfo((int)a0, 0, (int)a1, (vaddr_t)a2);
        break;
    case SYS_rt_tgsigqueueinfo:
        ret = (int)a1 > 0 ? sys_rt_sigqueueinfo((int)a0, (int)a1, (int)a2, (vaddr_t)a3) : -EINVAL;
        break;
    case SYS_sigaltstack:
        ret = sys_sigaltstack(f, (vaddr_t)a0, (vaddr_t)a1);
        break;
    case SYS_setitimer:
        ret = sys_itimer((int)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_getitimer:
        ret = sys_itimer((int)a0, 0, (vaddr_t)a1);
        break;
    case SYS_timer_create:
        ret = sys_timer_create((int)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_timer_settime:
        ret = sys_timer_settime((int)a0, (int)a1, (vaddr_t)a2, (vaddr_t)a3);
        break;
    case SYS_timer_gettime:
        ret = sys_timer_gettime((int)a0, (vaddr_t)a1);
        break;
    case SYS_timer_getoverrun:
        ret = sys_timer_getoverrun((int)a0);
        break;
    case SYS_timer_delete:
        ret = sys_timer_delete((int)a0);
        break;
    case SYS_eventfd2:
        ret = sys_eventfd2((uint32_t)a0, (int)a1);
        break;
    case SYS_signalfd4:
        ret = sys_signalfd4((int)a0, (vaddr_t)a1, (size_t)a2, (int)a3);
        break;
    case SYS_timerfd_create:
        ret = sys_timerfd_create((int)a0, (int)a1);
        break;
    case SYS_timerfd_settime:
        ret = sys_timerfd_settime((int)a0, (int)a1, (vaddr_t)a2, (vaddr_t)a3);
        break;
    case SYS_timerfd_gettime:
        ret = sys_timerfd_gettime((int)a0, (vaddr_t)a1);
        break;
    case SYS_waitid:
        ret = sys_waitid((int)a0, (int)a1, (vaddr_t)a2, (int)a3);
        break;
    case SYS_rt_sigreturn:
        signal_return(f);
        proc_current()->in_syscall = false;
        return;
    case SYS_setuid:
    case SYS_setgid:
        ret = in_cap_mode() ? -ECAPMODE : sys_setid(sysno == SYS_setgid, (uint32_t)a0);
        break;
    case SYS_setreuid:
    case SYS_setregid:
        ret = in_cap_mode() ? -ECAPMODE : sys_setreid(sysno == SYS_setregid, (uint32_t)a0, (uint32_t)a1);
        break;
    case SYS_setresuid:
    case SYS_setresgid:
        ret = in_cap_mode() ? -ECAPMODE : sys_setresid(sysno == SYS_setresgid, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2);
        break;
    case SYS_getresuid:
    case SYS_getresgid:
        ret = sys_getresid(sysno == SYS_getresgid, (vaddr_t)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_getgroups:
        ret = sys_getgroups((int)a0, (vaddr_t)a1);
        break;
    case SYS_setgroups:
        ret = in_cap_mode() ? -ECAPMODE : sys_setgroups((int)a0, (vaddr_t)a1);
        break;
    case SYS_times:
        ret = sys_times((vaddr_t)a0);
        break;
    case SYS_setpgid:
        ret = proc_setpgid((int)a0, (int)a1);
        break;
    case SYS_getpgid:
        ret = proc_getpgid((int)a0);
        break;
    case SYS_getsid:
        ret = proc_getsid((int)a0);
        break;
    case SYS_setsid:
        ret = proc_setsid();
        break;
    case SYS_uname:
        ret = sys_uname((vaddr_t)a0);
        break;
    case SYS_getrusage:
        ret = sys_getrusage((int)a0, (vaddr_t)a1);
        break;
    case SYS_umask:
        ret = (long)proc_umask((uint32_t)a0);
        break;
    case SYS_gettimeofday:
        ret = sys_gettimeofday((vaddr_t)a0);
        break;
    case SYS_getpid:
        ret = (long)proc_current()->tgid;
        break;
    case SYS_gettid:
        ret = (long)proc_current()->pid;
        break;
    case SYS_socket:
        ret = sys_socket((int)a0, (int)a1, (int)a2);
        break;
    case SYS_socketpair:
        ret = sys_socketpair((int)a0, (int)a1, (int)a2, (vaddr_t)a3);
        break;
    case SYS_bind:
        ret = sys_bind((int)a0, (vaddr_t)a1, (uint32_t)a2);
        break;
    case SYS_listen:
        ret = sys_listen((int)a0, (int)a1);
        break;
    case SYS_accept:
    case SYS_accept4:
        ret = sys_accept((int)a0, (vaddr_t)a1, (vaddr_t)a2,
                         sysno == SYS_accept4 ? (int)a3 : 0);
        break;
    case SYS_connect:
        ret = sys_connect((int)a0, (vaddr_t)a1, (uint32_t)a2);
        break;
    case SYS_getsockname:
        ret = sys_getsockname((int)a0, (vaddr_t)a1, (vaddr_t)a2, false);
        break;
    case SYS_getpeername:
        ret = sys_getsockname((int)a0, (vaddr_t)a1, (vaddr_t)a2, true);
        break;
    case SYS_sendto:
        ret = sys_sendto((int)a0, (vaddr_t)a1, (size_t)a2,
                         (int)a3, (vaddr_t)a4, (uint32_t)a5);
        break;
    case SYS_recvfrom:
        ret = sys_recvfrom((int)a0, (vaddr_t)a1, (size_t)a2,
                           (int)a3, (vaddr_t)a4, (vaddr_t)a5);
        break;
    case SYS_sendmsg:
        ret = sys_sendmsg((int)a0, (vaddr_t)a1, (int)a2);
        break;
    case SYS_recvmsg:
        ret = sys_recvmsg((int)a0, (vaddr_t)a1, (int)a2);
        break;
    case SYS_sendmmsg:
        ret = sys_sendmmsg((int)a0, (vaddr_t)a1, (uint32_t)a2, (int)a3);
        break;
    case SYS_recvmmsg:
        ret = sys_recvmmsg((int)a0, (vaddr_t)a1, (uint32_t)a2, (int)a3, (vaddr_t)a4);
        break;
    case SYS_setsockopt:
        ret = sys_setsockopt((int)a0, (int)a1, (int)a2, (vaddr_t)a3, (uint32_t)a4);
        break;
    case SYS_getsockopt:
        ret = sys_getsockopt((int)a0, (int)a1, (int)a2, (vaddr_t)a3, (vaddr_t)a4);
        break;
    case SYS_shutdown:
        ret = sys_shutdown((int)a0, (int)a1);
        break;
    case SYS_getppid:
        ret = (long)proc_current()->parent_pid;
        break;
    case SYS_getuid:
        ret = (long)proc_current()->group->uid;
        break;
    case SYS_geteuid:
        ret = (long)proc_current()->group->euid;
        break;
    case SYS_getgid:
        ret = (long)proc_current()->group->gid;
        break;
    case SYS_getegid:
        ret = (long)proc_current()->group->egid;
        break;
    case SYS_brk:
        ret = (long)mm_brk(proc_current()->group->mm, (vaddr_t)a0);
        break;
    case SYS_munmap:
        ret = mm_munmap(proc_current()->group->mm, (vaddr_t)a0, (size_t)a1);
        break;
    case SYS_mremap:
        ret = mm_mremap(proc_current()->group->mm, (vaddr_t)a0, (size_t)a1, (size_t)a2, (int)a3);
        break;
    case SYS_msync:
        ret = mm_msync(proc_current()->group->mm, (vaddr_t)a0, (size_t)a1, (int)a2);
        break;
    case SYS_mlock:
    case SYS_munlock:
        ret = mm_mlock(proc_current()->group->mm, (vaddr_t)a0, (size_t)a1, sysno == SYS_mlock);
        break;
    case SYS_mlockall:
        ret = mm_mlockall(proc_current()->group->mm, (int)a0);
        break;
    case SYS_munlockall:
        ret = mm_munlockall(proc_current()->group->mm);
        break;
    case SYS_clone: {
        uint64_t flags = a0;
        vaddr_t stack = (vaddr_t)a1;
        if (((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) ||
            ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND))) {
            ret = -EINVAL;
            break;
        }
        if ((flags & CLONE_THREAD) && stack == 0) {
            stack = arch_user_sp(f);
        }
        ret = proc_clone(f, flags, stack, (vaddr_t)a2, a3, (vaddr_t)a4);
        if (ret > 0 && proc_current()->tracer) {
            ptrace_note_clone(flags, (int)ret);
        }
        break;
    }
    case SYS_execve:
    case SYS_execveat:
        ret = sysno == SYS_execve
                  ? sys_execve(f, (vaddr_t)a0, (vaddr_t)a1, (vaddr_t)a2)
                  : sys_execveat(f, (int)a0, (vaddr_t)a1, (vaddr_t)a2, (vaddr_t)a3, (int)a4);
        if (ret == 0) {
            if (proc_current()->tracer) {
                ptrace_note_exec(proc_current()->pid);
            }
            return;
        }
        break;
    case SYS_personality: {
        struct proc_group *g = proc_current()->group;
        ret = g->personality;
        if ((uint32_t)a0 != 0xffffffffU) {
            g->personality = (uint32_t)a0;
        }
        break;
    }
    case SYS_ptrace:
        ret = in_cap_mode() ? -ECAPMODE : proc_ptrace((long)a0, (int)a1, (vaddr_t)a2, a3);
        break;
    case SYS_process_vm_readv:
    case SYS_process_vm_writev:
        ret = in_cap_mode() ? -ECAPMODE : proc_process_vm((int)a0, (vaddr_t)a1, (size_t)a2, (vaddr_t)a3, (size_t)a4, a5,
                              sysno == SYS_process_vm_writev);
        break;
    case SYS_mmap:
        ret = sys_mmap((vaddr_t)a0, (size_t)a1, (int)a2, (int)a3, (int)a4, (int64_t)a5);
        break;
    case SYS_mprotect:
        ret = mm_mprotect(proc_current()->group->mm, (vaddr_t)a0, (size_t)a1, (int)a2);
        break;
    case SYS_madvise:
        ret = mm_madvise(proc_current()->group->mm, (vaddr_t)a0, (size_t)a1, (int)a2);
        break;
    case SYS_membarrier:
        ret = sys_membarrier((int)a0, (unsigned)a1);
        break;
#ifdef ARCH_RISCV_FLUSH_ICACHE
    case SYS_riscv_flush_icache: // __clear_cache(): make code this process wrote executable
        smp_sync_instructions();
        ret = 0;
        break;
#endif
    case SYS_prctl:
        ret = sys_prctl((int)a0, a1);
        break;
    case SYS_prlimit64:
        ret = sys_prlimit64((int)a0, (int)a1, (vaddr_t)a2, (vaddr_t)a3);
        break;
    case SYS_getrandom:
        ret = sys_getrandom((vaddr_t)a0, (size_t)a1);
        break;
    case SYS_wait4:
        ret = sys_wait4((int)a0, (vaddr_t)a1, (int)a2, (vaddr_t)a3);
        break;
    case SYS_vos_spawn:
        ret = sys_vos_spawn_common((vaddr_t)a0, (vaddr_t)a1, 0);
        break;
    case SYS_vos_spawn_ex:
        ret = sys_vos_spawn_common((vaddr_t)a0, (vaddr_t)a1, (vaddr_t)a2);
        break;
    case SYS_swapon:
        ret = sys_swapon((vaddr_t)a0, (int)a1);
        break;
    case SYS_swapoff:
        ret = sys_swapoff((vaddr_t)a0);
        break;
    case SYS_port_create:
    case SYS_port_send_right:
    case SYS_port_send:
    case SYS_port_recv:
    case SYS_port_call:
    case SYS_port_send_short:
    case SYS_port_recv_short:
    case SYS_port_publish:
    case SYS_port_lookup: {
        const uint64_t args[6] = {a0, a1, a2, a3, a4, a5};
        ret = sys_port(sysno, args, f);
        break;
    }
    case SYS_wq_create:
    case SYS_wq_ctl:
    case SYS_wq_wait: {
        const uint64_t args[6] = {a0, a1, a2, a3, a4, a5};
        ret = sys_wq(sysno, args);
        break;
    }
    case SYS_cap_enter:
        ret = sys_cap_enter();
        break;
    case SYS_cap_getmode:
        ret = sys_cap_getmode((vaddr_t)a0);
        break;
    case SYS_cap_rights_limit:
        ret = sys_cap_rights_limit((int)a0, a1);
        break;
    case SYS_cap_rights_get:
        ret = sys_cap_rights_get((int)a0, (vaddr_t)a1);
        break;
    default: {
        // Report each missing call once: programs that probe for one may retry it in a loop.
        static uint64_t reported[8];
        uint64_t bit = 1UL << (sysno % 64);
        if (sysno < 0 || sysno >= 512 || !(__atomic_fetch_or(&reported[sysno / 64], bit, __ATOMIC_RELAXED) & bit)) {
            printf("[SYSCALL] unimplemented sysno=%ld (pid=%d, pc=%lx)\n",
                   sysno, proc_current()->pid, arch_user_pc(f));
        }
        ret = -ENOSYS;
        break;
    }
    }

    TRACE(TRACE_SYSRET, sysno, ret, 0);
    arch_syscall_set_ret(f, (uint64_t)ret);
    proc_current()->restarting = false;
    proc_release_held();
    blk_throttle();
}
