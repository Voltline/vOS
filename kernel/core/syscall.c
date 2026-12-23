// FILE: kernel/syscall.c
// OpenSBI ecall wrappers and Linux-aligned RISC-V user syscall dispatcher

#include "syscall.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "trap.h"
#include "vfs.h"

#define SYS_PATH_MAX   256
#define SYS_IO_BUF_MAX 1024
#define TIMEBASE_HZ    10000000UL // QEMU virt 10 MHz mtimer

struct sbiret sbi_call(
    long arg0, long arg1, long arg2, long arg3,
    long arg4, long arg5, long fid, long eid)
{
    register long a0 __asm__("a0") = arg0;
    register long a1 __asm__("a1") = arg1;
    register long a2 __asm__("a2") = arg2;
    register long a3 __asm__("a3") = arg3;
    register long a4 __asm__("a4") = arg4;
    register long a5 __asm__("a5") = arg5;
    register long a6 __asm__("a6") = fid;
    register long a7 __asm__("a7") = eid;

    __asm__ __volatile__(
        "ecall"
        : "=r"(a0), "=r"(a1)
        : "r"(a0), "r"(a1), "r"(a2), "r"(a3),
          "r"(a4), "r"(a5), "r"(a6), "r"(a7)
        : "memory"
    );
    return (struct sbiret){.error = a0, .value = a1};
}

void sbi_set_timer(uint64_t stime_value)
{
    sbi_call((long)stime_value, 0, 0, 0, 0, 0, 0, SBI_EID_TIME);
}

struct sbiret sbi_hart_start(uint64_t hartid, paddr_t start_addr, uint64_t opaque)
{
    return sbi_call((long)hartid, (long)start_addr, (long)opaque,
                    0, 0, 0, SBI_FID_HSM_HART_START, SBI_EID_HSM);
}

uint64_t read_time(void)
{
    uint64_t t;
    __asm__ __volatile__("rdtime %0" : "=r"(t));
    return t;
}

static int resolve_user_path(struct process *p, int dirfd, vaddr_t path_va,
                             char *out_norm, size_t out_size)
{
    char raw[SYS_PATH_MAX];
    if (!copy_str_from_user(p->root_pt, raw, path_va, sizeof(raw))) {
        return -EFAULT;
    }
    if (raw[0] != '/' && dirfd != AT_FDCWD) {
        return -ENOSYS;
    }
    const char *cwd = (p->group && p->group->cwd[0] != '\0') ? p->group->cwd : "/";
    return vfs_normalize_path(cwd, raw, out_norm, out_size);
}

static long sys_getcwd(vaddr_t buf_va, size_t size)
{
    struct process *p = proc_current();
    const char *cwd = (p->group && p->group->cwd[0] != '\0') ? p->group->cwd : "/";
    size_t len = 0;
    while (cwd[len]) {
        len++;
    }
    if (len + 1 > size) {
        return -ERANGE;
    }
    if (!copy_to_user(p->root_pt, buf_va, cwd, len + 1)) {
        return -EFAULT;
    }
    return (long)(len + 1);
}

static long sys_chdir(vaddr_t path_va)
{
    struct process *p = proc_current();
    char norm[SYS_PATH_MAX];
    int err = resolve_user_path(p, AT_FDCWD, path_va, norm, sizeof(norm));
    if (err != 0) {
        return err;
    }
    struct linux_stat st;
    err = vfs_stat(norm, &st);
    if (err != 0) {
        return err;
    }
    if ((st.st_mode & S_IFMT) != S_IFDIR) {
        return -ENOTDIR;
    }
    if (p->group) {
        spin_lock(&p->group->lock);
        strcpy(p->group->cwd, norm);
        spin_unlock(&p->group->lock);
    }
    return 0;
}

static long sys_mkdirat(int dirfd, vaddr_t path_va)
{
    struct process *p = proc_current();
    char norm[SYS_PATH_MAX];
    int err = resolve_user_path(p, dirfd, path_va, norm, sizeof(norm));
    if (err != 0) {
        return err;
    }
    return vfs_mkdir(norm);
}

static long sys_unlinkat(int dirfd, vaddr_t path_va, int flags)
{
    struct process *p = proc_current();
    char norm[SYS_PATH_MAX];
    int err = resolve_user_path(p, dirfd, path_va, norm, sizeof(norm));
    if (err != 0) {
        return err;
    }
    bool is_dir = (flags & AT_REMOVEDIR) != 0;
    return vfs_unlink(norm, is_dir);
}

static long sys_renameat(int olddirfd, vaddr_t oldpath_va, int newdirfd, vaddr_t newpath_va)
{
    struct process *p = proc_current();
    char old_norm[SYS_PATH_MAX];
    char new_norm[SYS_PATH_MAX];
    int err = resolve_user_path(p, olddirfd, oldpath_va, old_norm, sizeof(old_norm));
    if (err != 0) {
        return err;
    }
    err = resolve_user_path(p, newdirfd, newpath_va, new_norm, sizeof(new_norm));
    if (err != 0) {
        return err;
    }
    return vfs_rename(old_norm, new_norm);
}

static long sys_truncate(vaddr_t path_va, int64_t length)
{
    if (length < 0) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    char norm[SYS_PATH_MAX];
    int err = resolve_user_path(p, AT_FDCWD, path_va, norm, sizeof(norm));
    if (err != 0) {
        return err;
    }
    return vfs_truncate(norm, (size_t)length);
}

static long sys_ftruncate(int fd, int64_t length)
{
    if (length < 0) {
        return -EINVAL;
    }
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    return vfs_ftruncate(f, (size_t)length);
}

static long sys_readlinkat(int dirfd, vaddr_t path_va)
{
    struct process *p = proc_current();
    char norm[SYS_PATH_MAX];
    int err = resolve_user_path(p, dirfd, path_va, norm, sizeof(norm));
    if (err != 0) {
        return err;
    }
    struct linux_stat st;
    err = vfs_stat(norm, &st);
    if (err != 0) {
        return err;
    }
    // vFS does not currently have symlinks; POSIX readlinkat returns -EINVAL on non-symlinks.
    return -EINVAL;
}

static long sys_sched_getaffinity(size_t cpusetsize, vaddr_t mask_va)
{
    if (cpusetsize < sizeof(uint64_t)) {
        return -EINVAL;
    }
    int n = smp_online_count();
    if (n <= 0) {
        n = 1;
    }
    uint64_t mask = (n >= 64) ? ~0UL : ((1UL << n) - 1UL);
    if (!copy_to_user(proc_current()->root_pt, mask_va, &mask, sizeof(mask))) {
        return -EFAULT;
    }
    return (long)sizeof(mask);
}

static long sys_newfstatat(int dirfd, vaddr_t path_va, vaddr_t stat_va, int flags)
{
    struct process *p = proc_current();
    char raw[SYS_PATH_MAX];
    if (!copy_str_from_user(p->root_pt, raw, path_va, sizeof(raw))) {
        return -EFAULT;
    }

    struct linux_stat st;
    int err = 0;
    if ((flags & AT_EMPTY_PATH) && raw[0] == '\0') {
        struct file *f = proc_fd_get(p, dirfd);
        if (!f) {
            return -EBADF;
        }
        err = vfs_fstat(f, &st);
    } else {
        if (raw[0] != '/' && dirfd != AT_FDCWD) {
            return -ENOSYS;
        }
        char norm[SYS_PATH_MAX];
        const char *cwd = (p->group && p->group->cwd[0] != '\0') ? p->group->cwd : "/";
        err = vfs_normalize_path(cwd, raw, norm, sizeof(norm));
        if (err != 0) {
            return err;
        }
        err = vfs_stat(norm, &st);
    }

    if (err != 0) {
        return err;
    }
    if (!copy_to_user(p->root_pt, stat_va, &st, sizeof(st))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_openat(int dirfd, vaddr_t path_va, int flags)
{
    struct process *p = proc_current();
    char path[SYS_PATH_MAX];
    int err = resolve_user_path(p, dirfd, path_va, path, sizeof(path));
    if (err != 0) {
        return err;
    }

    struct file *f = vfs_open(path, flags, &err);
    if (!f) {
        return err;
    }

    uint8_t fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    int fd = proc_fd_alloc_flags(p, f, fd_flags);
    if (fd < 0) {
        vfs_close(f);
        return fd;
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
        return f->flags;
    case 4: // F_SETFL
        f->flags = (f->flags & O_ACCMODE) | ((int)arg & (O_APPEND | O_NONBLOCK));
        return 0;
    default:
        return 0;
    }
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
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }
    size_t cap = (count < SYS_IO_BUF_MAX) ? count : SYS_IO_BUF_MAX;
    uint8_t kbuf[SYS_IO_BUF_MAX];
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
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    return vfs_lseek(f, offset, whence);
}

static long sys_read(int fd, vaddr_t buf_va, size_t count)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }

    uint8_t kbuf[SYS_IO_BUF_MAX];
    size_t total = 0;
    while (total < count) {
        size_t chunk = (count - total < sizeof(kbuf)) ? (count - total) : sizeof(kbuf);
        ssize_t n = vfs_read(f, kbuf, chunk);
        if (n < 0) {
            return total > 0 ? (long)total : (long)n;
        }
        if (n == 0) {
            break;
        }
        if (!copy_to_user(p->root_pt, buf_va + total, kbuf, (size_t)n)) {
            return total > 0 ? (long)total : -EFAULT;
        }
        total += (size_t)n;
        if ((size_t)n < chunk) {
            break;
        }
    }
    return (long)total;
}

static long sys_write(int fd, vaddr_t buf_va, size_t count)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }

    uint8_t kbuf[SYS_IO_BUF_MAX];
    size_t total = 0;
    while (total < count) {
        size_t chunk = (count - total < sizeof(kbuf)) ? (count - total) : sizeof(kbuf);
        if (!copy_from_user(p->root_pt, kbuf, buf_va + total, chunk)) {
            return total > 0 ? (long)total : -EFAULT;
        }
        ssize_t n = vfs_write(f, kbuf, chunk);
        if (n < 0) {
            return total > 0 ? (long)total : (long)n;
        }
        total += (size_t)n;
        if ((size_t)n < chunk) {
            break;
        }
    }
    return (long)total;
}

static long sys_readv(int fd, vaddr_t iov_va, int iovcnt)
{
    if (iovcnt < 0 || iovcnt > 128) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct iovec iov;
        if (!copy_from_user(p->root_pt, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov))) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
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

static long sys_writev(int fd, vaddr_t iov_va, int iovcnt)
{
    if (iovcnt < 0 || iovcnt > 128) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct iovec iov;
        if (!copy_from_user(p->root_pt, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov))) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        long n = sys_write(fd, (vaddr_t)iov.iov_base, (size_t)iov.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
    }
    return total;
}

static long sys_pread64(int fd, vaddr_t buf_va, size_t count, int64_t offset)
{
    if (offset < 0) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f || !f->vnode || !f->vnode->ops || !f->vnode->ops->read) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }

    uint8_t kbuf[SYS_IO_BUF_MAX];
    size_t total = 0;
    while (total < count) {
        size_t chunk = (count - total < sizeof(kbuf)) ? (count - total) : sizeof(kbuf);
        ssize_t n = f->vnode->ops->read(f->vnode, (size_t)offset + total, kbuf, chunk);
        if (n < 0) {
            return total > 0 ? (long)total : (long)n;
        }
        if (n == 0) {
            break;
        }
        if (!copy_to_user(p->root_pt, buf_va + total, kbuf, (size_t)n)) {
            return total > 0 ? (long)total : -EFAULT;
        }
        total += (size_t)n;
        if ((size_t)n < chunk) {
            break;
        }
    }
    return (long)total;
}

static long sys_pwrite64(int fd, vaddr_t buf_va, size_t count, int64_t offset)
{
    if (offset < 0) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f || !f->vnode || !f->vnode->ops || !f->vnode->ops->write) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }

    uint8_t kbuf[SYS_IO_BUF_MAX];
    size_t total = 0;
    while (total < count) {
        size_t chunk = (count - total < sizeof(kbuf)) ? (count - total) : sizeof(kbuf);
        if (!copy_from_user(p->root_pt, kbuf, buf_va + total, chunk)) {
            return total > 0 ? (long)total : -EFAULT;
        }
        ssize_t n = f->vnode->ops->write(f->vnode, (size_t)offset + total, kbuf, chunk);
        if (n < 0) {
            return total > 0 ? (long)total : (long)n;
        }
        total += (size_t)n;
        if ((size_t)n < chunk) {
            break;
        }
    }
    return (long)total;
}

static long sys_fstat(int fd, vaddr_t stat_va)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    struct linux_stat st;
    int err = vfs_fstat(f, &st);
    if (err != 0) {
        return err;
    }
    if (!copy_to_user(p->root_pt, stat_va, &st, sizeof(st))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_ioctl(int fd, unsigned long req, vaddr_t arg_va)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    return tty_ioctl(f, req, arg_va, p->root_pt);
}

static long sys_faccessat(int dirfd, vaddr_t path_va)
{
    struct process *p = proc_current();
    char norm[SYS_PATH_MAX];
    int err = resolve_user_path(p, dirfd, path_va, norm, sizeof(norm));
    if (err != 0) {
        return err;
    }
    struct linux_stat st;
    return vfs_stat(norm, &st);
}

struct linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

static long sys_ppoll(vaddr_t fds_va, size_t nfds, vaddr_t tmo_va)
{
    if (nfds > 64) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct linux_pollfd kfds[64];
    if (nfds > 0 && !copy_from_user(p->root_pt, kfds, fds_va, nfds * sizeof(struct linux_pollfd))) {
        return -EFAULT;
    }

    bool has_timeout = false;
    uint64_t deadline = 0;
    if (tmo_va != 0) {
        struct timespec ts;
        if (!copy_from_user(p->root_pt, &ts, tmo_va, sizeof(ts))) {
            return -EFAULT;
        }
        has_timeout = true;
        uint64_t ms = (ts.tv_sec > 0 ? (uint64_t)ts.tv_sec * 1000UL : 0) +
                      (ts.tv_nsec > 0 ? (uint64_t)ts.tv_nsec / 1000000UL : 0);
        deadline = timer_ticks() + ((ms + 9UL) / 10UL);
    }

    for (;;) {
        int ready = 0;
        for (size_t i = 0; i < nfds; i++) {
            kfds[i].revents = 0;
            if (kfds[i].fd < 0) {
                continue;
            }
            struct file *f = proc_fd_get(p, kfds[i].fd);
            if (!f) {
                kfds[i].revents = POLLNVAL;
                ready++;
            } else {
                short rev = vfs_poll_events(f, kfds[i].events);
                if (rev != 0) {
                    kfds[i].revents = rev;
                    ready++;
                }
            }
        }
        if (ready > 0 || (has_timeout && timer_ticks() >= deadline)) {
            if (nfds > 0 && !copy_to_user(p->root_pt, fds_va, kfds, nfds * sizeof(struct linux_pollfd))) {
                return -EFAULT;
            }
            return ready;
        }
        proc_yield();
    }
}

static long sys_pselect6(int nfds, vaddr_t rfds_va, vaddr_t wfds_va, vaddr_t efds_va, vaddr_t tmo_va)
{
    if (nfds < 0 || nfds > PROC_MAX_FDS) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    uint64_t rmask = 0, wmask = 0;
    if (rfds_va && !copy_from_user(p->root_pt, &rmask, rfds_va, sizeof(rmask))) return -EFAULT;
    if (wfds_va && !copy_from_user(p->root_pt, &wmask, wfds_va, sizeof(wmask))) return -EFAULT;

    bool has_timeout = false;
    uint64_t deadline = 0;
    if (tmo_va != 0) {
        struct timespec ts;
        if (!copy_from_user(p->root_pt, &ts, tmo_va, sizeof(ts))) {
            return -EFAULT;
        }
        has_timeout = true;
        uint64_t ms = (ts.tv_sec > 0 ? (uint64_t)ts.tv_sec * 1000UL : 0) +
                      (ts.tv_nsec > 0 ? (uint64_t)ts.tv_nsec / 1000000UL : 0);
        deadline = timer_ticks() + ((ms + 9UL) / 10UL);
    }

    for (;;) {
        uint64_t out_r = 0, out_w = 0, out_e = 0;
        int ready = 0;
        for (int fd = 0; fd < nfds; fd++) {
            uint64_t bit = 1UL << fd;
            if (!((rmask | wmask) & bit)) {
                continue;
            }
            struct file *f = proc_fd_get(p, fd);
            if (!f) {
                return -EBADF;
            }
            short want = (short)(((rmask & bit) ? POLLIN : 0) | ((wmask & bit) ? POLLOUT : 0));
            short rev = vfs_poll_events(f, want);
            if (rev & (POLLIN | POLLHUP)) {
                out_r |= bit;
                ready++;
            }
            if (rev & POLLOUT) {
                out_w |= bit;
                ready++;
            }
        }
        if (ready > 0 || (has_timeout && timer_ticks() >= deadline)) {
            if (rfds_va) copy_to_user(p->root_pt, rfds_va, &out_r, sizeof(out_r));
            if (wfds_va) copy_to_user(p->root_pt, wfds_va, &out_w, sizeof(out_w));
            if (efds_va) copy_to_user(p->root_pt, efds_va, &out_e, sizeof(out_e));
            return ready;
        }
        proc_yield();
    }
}

static long sys_gettimeofday(vaddr_t tv_va)
{
    if (!tv_va) {
        return 0;
    }
    uint64_t t = read_time();
    struct {
        int64_t tv_sec;
        int64_t tv_usec;
    } tv;
    tv.tv_sec = (int64_t)(t / TIMEBASE_HZ);
    tv.tv_usec = (int64_t)((t % TIMEBASE_HZ) / (TIMEBASE_HZ / 1000000UL));
    if (!copy_to_user(proc_current()->root_pt, tv_va, &tv, sizeof(tv))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_getrandom(vaddr_t buf_va, size_t len)
{
    if (len == 0) {
        return 0;
    }
    if (len > 256) {
        len = 256;
    }
    uint8_t kbuf[256];
    uint64_t s = read_time() ^ ((uint64_t)proc_current()->pid << 32) ^ 0x9e3779b97f4a7c15UL;
    for (size_t i = 0; i < len; i++) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        kbuf[i] = (uint8_t)(s & 0xff);
    }
    if (!copy_to_user(proc_current()->root_pt, buf_va, kbuf, len)) {
        return -EFAULT;
    }
    return (long)len;
}

static long sys_execve(struct trap_frame *tf, vaddr_t path_va, vaddr_t argv_va, vaddr_t envp_va)
{
    struct process *p = proc_current();
    char path[SYS_PATH_MAX];
    int err = resolve_user_path(p, AT_FDCWD, path_va, path, sizeof(path));
    if (err != 0) {
        return err;
    }

    char (*arg_bufs)[PROC_ARG_MAX_LEN] = kmalloc(PROC_MAX_ARGS * PROC_ARG_MAX_LEN);
    char (*env_bufs)[PROC_ENV_MAX_LEN] = kmalloc(PROC_MAX_ENVS * PROC_ENV_MAX_LEN);
    const char **argv_ptrs = (const char **)kmalloc(sizeof(char *) * PROC_MAX_ARGS);
    const char **envp_ptrs = (const char **)kmalloc(sizeof(char *) * PROC_MAX_ENVS);
    int argc = 0;
    int envc = 0;
    long ret = 0;

    if (argv_va != 0) {
        while (argc < PROC_MAX_ARGS) {
            uint64_t user_str_va = 0;
            if (!copy_from_user(p->root_pt, &user_str_va,
                                argv_va + (uint64_t)argc * sizeof(uint64_t), sizeof(uint64_t))) {
                ret = -EFAULT;
                goto out;
            }
            if (user_str_va == 0) {
                break;
            }
            if (!copy_str_from_user(p->root_pt, arg_bufs[argc], (vaddr_t)user_str_va, PROC_ARG_MAX_LEN)) {
                ret = -EFAULT;
                goto out;
            }
            argv_ptrs[argc] = arg_bufs[argc];
            argc++;
        }
    }

    if (envp_va != 0) {
        while (envc < PROC_MAX_ENVS) {
            uint64_t user_str_va = 0;
            if (!copy_from_user(p->root_pt, &user_str_va,
                                envp_va + (uint64_t)envc * sizeof(uint64_t), sizeof(uint64_t))) {
                ret = -EFAULT;
                goto out;
            }
            if (user_str_va == 0) {
                break;
            }
            if (!copy_str_from_user(p->root_pt, env_bufs[envc], (vaddr_t)user_str_va, PROC_ENV_MAX_LEN)) {
                ret = -EFAULT;
                goto out;
            }
            envp_ptrs[envc] = env_bufs[envc];
            envc++;
        }
    }

    ret = proc_execve(tf, path, argc, argc > 0 ? argv_ptrs : NULL,
                      envc, envc > 0 ? envp_ptrs : NULL);
out:
    kfree(envp_ptrs);
    kfree(argv_ptrs);
    kfree(env_bufs);
    kfree(arg_bufs);
    return ret;
}

static long sys_brk(vaddr_t new_brk)
{
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    if (new_brk == 0 || new_brk < g->brk_base || new_brk >= USER_MMAP_BASE) {
        long cur = (long)g->brk_cur;
        spin_unlock(&g->lock);
        return cur;
    }

    vaddr_t old_end = align_up(g->brk_cur, PAGE_SIZE);
    vaddr_t new_end = align_up(new_brk, PAGE_SIZE);

    if (new_end > old_end) {
        for (vaddr_t va = old_end; va < new_end; va += PAGE_SIZE) {
            paddr_t pa = alloc_page();
            vmm_map_page(p->root_pt, va, pa, PTE_R | PTE_W | PTE_U);
        }
    } else if (new_end < old_end) {
        for (vaddr_t va = new_end; va < old_end; va += PAGE_SIZE) {
            paddr_t pa = 0;
            if (vmm_translate(p->root_pt, va, &pa, NULL)) {
                vmm_unmap_page(p->root_pt, va);
                free_page(pa);
            }
        }
    }

    g->brk_cur = new_brk;
    long cur = (long)g->brk_cur;
    spin_unlock(&g->lock);
    return cur;
}

static long sys_mmap(vaddr_t addr, size_t len, int prot, int flags, int fd, int64_t offset)
{
    if (len == 0 || offset < 0 || !is_aligned((uint64_t)offset, PAGE_SIZE)) {
        return -EINVAL;
    }

    struct process *p = proc_current();
    struct proc_group *g = p->group;
    struct file *backed = NULL;
    if (!(flags & MAP_ANONYMOUS)) {
        if (flags & MAP_SHARED) {
            return -EINVAL;
        }
        backed = proc_fd_get(p, fd);
        if (!backed || !backed->vnode || !backed->vnode->ops || !backed->vnode->ops->read) {
            return -EBADF;
        }
    }

    size_t aligned_len = align_up(len, PAGE_SIZE);

    uint64_t pte_flags = PTE_U;
    if (prot & PROT_READ)  pte_flags |= PTE_R;
    if (prot & PROT_WRITE) pte_flags |= PTE_W;
    if (prot & PROT_EXEC)  pte_flags |= PTE_X;
    if ((pte_flags & (PTE_R | PTE_W | PTE_X)) == 0) {
        pte_flags |= PTE_R | PTE_W;
    }

    spin_lock(&g->lock);
    vaddr_t base;
    if ((flags & MAP_FIXED) && addr != 0) {
        if (!is_aligned(addr, PAGE_SIZE)) {
            spin_unlock(&g->lock);
            return -EINVAL;
        }
        base = addr;
    } else {
        if (g->mmap_next + aligned_len >= USER_STACK_TOP - USER_STACK_SIZE) {
            spin_unlock(&g->lock);
            return -ENOMEM;
        }
        base = g->mmap_next;
        g->mmap_next += aligned_len;
    }

    for (size_t off = 0; off < aligned_len; off += PAGE_SIZE) {
        paddr_t pa = 0;
        if (!vmm_translate(p->root_pt, base + off, &pa, NULL)) {
            pa = alloc_page();
        }
        if (backed) {
            size_t file_off = (size_t)offset + off;
            size_t to_read = (off + PAGE_SIZE <= len) ? PAGE_SIZE : (len - off);
            if (to_read > 0) {
                backed->vnode->ops->read(backed->vnode, file_off, (void *)(uintptr_t)pa, to_read);
            }
        }
        vmm_map_page(p->root_pt, base + off, pa, pte_flags);
    }
    spin_unlock(&g->lock);
    return (long)base;
}

static long sys_mprotect(vaddr_t addr, size_t len, int prot)
{
    if (!is_aligned(addr, PAGE_SIZE)) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    size_t aligned_len = align_up(len, PAGE_SIZE);

    uint64_t pte_flags = PTE_U;
    if (prot & PROT_READ)  pte_flags |= PTE_R;
    if (prot & PROT_WRITE) pte_flags |= PTE_W;
    if (prot & PROT_EXEC)  pte_flags |= PTE_X;
    if ((pte_flags & (PTE_R | PTE_W | PTE_X)) == 0) {
        pte_flags |= PTE_R;
    }

    spin_lock(&g->lock);
    for (size_t off = 0; off < aligned_len; off += PAGE_SIZE) {
        paddr_t pa = 0;
        uint64_t old_flags = 0;
        if (vmm_translate(p->root_pt, addr + off, &pa, &old_flags) && (old_flags & PTE_U)) {
            vmm_map_page(p->root_pt, addr + off, pa, pte_flags);
        }
    }
    spin_unlock(&g->lock);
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
    strcpy(uts.nodename, "vos-rv64");
    strcpy(uts.release, "0.4.0");
    strcpy(uts.version, "vOS RV64 Sv39");
    strcpy(uts.machine, "riscv64");
    strcpy(uts.domainname, "local");
    if (!copy_to_user(proc_current()->root_pt, buf_va, &uts, sizeof(uts))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_munmap(vaddr_t addr, size_t len)
{
    if (!is_aligned(addr, PAGE_SIZE) || len == 0) {
        return -EINVAL;
    }

    struct process *p = proc_current();
    struct proc_group *g = p->group;
    size_t aligned_len = align_up(len, PAGE_SIZE);
    spin_lock(&g->lock);
    for (size_t off = 0; off < aligned_len; off += PAGE_SIZE) {
        paddr_t pa = 0;
        uint64_t flags = 0;
        if (vmm_translate(p->root_pt, addr + off, &pa, &flags) && (flags & PTE_U)) {
            vmm_unmap_page(p->root_pt, addr + off);
            free_page(pa);
        }
    }
    spin_unlock(&g->lock);
    return 0;
}

static long sys_futex(vaddr_t uaddr, int op, uint32_t val, vaddr_t timeout_va)
{
    int cmd = op & FUTEX_CMD_MASK;
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
        uint64_t timeout_ticks = 0;
        if (timeout_va != 0) {
            struct timespec ts;
            if (!copy_from_user(proc_current()->root_pt, &ts, timeout_va, sizeof(ts))) {
                return -EFAULT;
            }
            if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
                return -EINVAL;
            }
            // Timer runs at 100 Hz (10 ms/tick).
            uint64_t ms = (uint64_t)ts.tv_sec * 1000UL + (uint64_t)ts.tv_nsec / 1000000UL;
            timeout_ticks = (ms + 9UL) / 10UL;
            if (timeout_ticks == 0 && (ts.tv_sec > 0 || ts.tv_nsec > 0)) {
                timeout_ticks = 1;
            }
        }
        return proc_futex_wait(uaddr, val, timeout_ticks);
    }
    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        return proc_futex_wake(uaddr, (int)val);
    }
    return -ENOSYS;
}

static long sys_nanosleep(vaddr_t req_va)
{
    struct timespec req;
    if (!copy_from_user(proc_current()->root_pt, &req, req_va, sizeof(req))) {
        return -EFAULT;
    }
    if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000L) {
        return -EINVAL;
    }
    uint64_t ms = (uint64_t)req.tv_sec * 1000UL + (uint64_t)req.tv_nsec / 1000000UL;
    uint64_t ticks = (ms + 9UL) / 10UL;
    if (ticks == 0 && (req.tv_sec > 0 || req.tv_nsec > 0)) {
        ticks = 1;
    }
    proc_sleep_ticks(ticks);
    return 0;
}

// Linux RV64 musl k_sigaction layout (no SA_RESTORER on RISC-V).
struct linux_rt_sigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t mask;
    uint64_t unused;
};

static long sys_rt_sigaction(int sig, vaddr_t act_va, vaddr_t oldact_va)
{
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    spin_lock(&g->lock);
    if (oldact_va != 0) {
        struct linux_rt_sigaction old;
        old.handler = g->sigactions[sig].handler;
        old.flags = g->sigactions[sig].flags;
        old.mask = g->sigactions[sig].mask;
        old.unused = 0;
        if (!copy_to_user(p->root_pt, oldact_va, &old, sizeof(old))) {
            spin_unlock(&g->lock);
            return -EFAULT;
        }
    }
    if (act_va != 0) {
        struct linux_rt_sigaction act;
        if (!copy_from_user(p->root_pt, &act, act_va, sizeof(act))) {
            spin_unlock(&g->lock);
            return -EFAULT;
        }
        g->sigactions[sig].handler = act.handler;
        g->sigactions[sig].flags = act.flags;
        g->sigactions[sig].restorer = 0;
        g->sigactions[sig].mask = act.mask;
    }
    spin_unlock(&g->lock);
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
        set &= ~((1UL << SIGKILL) | (1UL << SIGSTOP));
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

static long sys_clock_gettime(vaddr_t tp_va)
{
    uint64_t t = read_time();
    struct timespec ts;
    ts.tv_sec = (int64_t)(t / TIMEBASE_HZ);
    ts.tv_nsec = (int64_t)((t % TIMEBASE_HZ) * (1000000000UL / TIMEBASE_HZ));

    if (!copy_to_user(proc_current()->root_pt, tp_va, &ts, sizeof(ts))) {
        return -EFAULT;
    }
    return 0;
}

static long sys_vos_spawn_common(vaddr_t path_va, vaddr_t argv_va, vaddr_t envp_va)
{
    struct process *p = proc_current();
    char path[SYS_PATH_MAX];
    int err = resolve_user_path(p, AT_FDCWD, path_va, path, sizeof(path));
    if (err != 0) {
        return err;
    }

    char (*arg_bufs)[PROC_ARG_MAX_LEN] = kmalloc(PROC_MAX_ARGS * PROC_ARG_MAX_LEN);
    char (*env_bufs)[PROC_ENV_MAX_LEN] = kmalloc(PROC_MAX_ENVS * PROC_ENV_MAX_LEN);
    const char *argv_ptrs[PROC_MAX_ARGS];
    const char *envp_ptrs[PROC_MAX_ENVS];
    int argc = 0;
    int envc = 0;
    long ret = 0;

    if (argv_va != 0) {
        while (argc < PROC_MAX_ARGS) {
            uint64_t user_str_va = 0;
            if (!copy_from_user(p->root_pt, &user_str_va,
                                argv_va + (uint64_t)argc * sizeof(uint64_t), sizeof(uint64_t))) {
                ret = -EFAULT;
                goto out;
            }
            if (user_str_va == 0) {
                break;
            }
            if (!copy_str_from_user(p->root_pt, arg_bufs[argc], (vaddr_t)user_str_va, PROC_ARG_MAX_LEN)) {
                ret = -EFAULT;
                goto out;
            }
            argv_ptrs[argc] = arg_bufs[argc];
            argc++;
        }
    }

    if (envp_va != 0) {
        while (envc < PROC_MAX_ENVS) {
            uint64_t user_str_va = 0;
            if (!copy_from_user(p->root_pt, &user_str_va,
                                envp_va + (uint64_t)envc * sizeof(uint64_t), sizeof(uint64_t))) {
                ret = -EFAULT;
                goto out;
            }
            if (user_str_va == 0) {
                break;
            }
            if (!copy_str_from_user(p->root_pt, env_bufs[envc], (vaddr_t)user_str_va, PROC_ENV_MAX_LEN)) {
                ret = -EFAULT;
                goto out;
            }
            envp_ptrs[envc] = env_bufs[envc];
            envc++;
        }
    }

    ret = proc_spawn_path_env(path, argc, argc > 0 ? argv_ptrs : NULL,
                              envc, envc > 0 ? envp_ptrs : NULL);
out:
    kfree(env_bufs);
    kfree(arg_bufs);
    return ret;
}

static long sys_wait4(int pid, vaddr_t wstatus_va, int options)
{
    int wstatus = 0;
    int child_pid = proc_wait_ex(pid, options, &wstatus);
    if (child_pid <= 0) {
        return child_pid;
    }
    if (wstatus_va != 0) {
        int32_t ws = wstatus;
        if (!copy_to_user(proc_current()->root_pt, wstatus_va, &ws, sizeof(ws))) {
            return -EFAULT;
        }
    }
    return child_pid;
}

// ===== POSIX Socket Syscalls =====

static long sys_socket(int domain, int type, int protocol)
{
    int err = 0;
    struct vnode *vn = net_socket_create(domain, type, protocol, &err);
    if (!vn) {
        return err;
    }
    uint8_t fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    struct file *f = vfs_file_from_vnode(vn, O_RDWR);
    int fd = proc_fd_alloc_flags(proc_current(), f, fd_flags);
    if (fd < 0) {
        vfs_close(f);
        return fd;
    }
    return fd;
}

static long sys_bind(int fd, vaddr_t addr_va, uint32_t addrlen)
{
    if (addrlen < sizeof(struct sockaddr_in)) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    struct sockaddr_in addr;
    if (!copy_from_user(p->root_pt, &addr, addr_va, sizeof(addr))) {
        return -EFAULT;
    }
    return net_socket_bind(f->vnode, &addr);
}

static long sys_listen(int fd, int backlog)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    return net_socket_listen(f->vnode, backlog);
}

static long sys_accept(int fd, vaddr_t addr_va, vaddr_t addrlen_va)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    struct sockaddr_in peer;
    int err = 0;
    struct vnode *child_vn = net_socket_accept(f->vnode, &peer, &err);
    if (!child_vn) {
        return err;
    }
    struct file *cf = vfs_file_from_vnode(child_vn, O_RDWR);
    int cfd = proc_fd_alloc(p, cf);
    if (cfd < 0) {
        vfs_close(cf);
        return cfd;
    }
    if (addr_va != 0 && addrlen_va != 0) {
        uint32_t ulen = 0;
        if (copy_from_user(p->root_pt, &ulen, addrlen_va, sizeof(ulen))) {
            uint32_t copy_len = ulen < sizeof(peer) ? ulen : (uint32_t)sizeof(peer);
            copy_to_user(p->root_pt, addr_va, &peer, copy_len);
            uint32_t full_len = (uint32_t)sizeof(peer);
            copy_to_user(p->root_pt, addrlen_va, &full_len, sizeof(full_len));
        }
    }
    return cfd;
}

static long sys_connect(int fd, vaddr_t addr_va, uint32_t addrlen)
{
    if (addrlen < sizeof(struct sockaddr_in)) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    struct sockaddr_in addr;
    if (!copy_from_user(p->root_pt, &addr, addr_va, sizeof(addr))) {
        return -EFAULT;
    }
    return net_socket_connect(f->vnode, &addr);
}

static long sys_sendto(int fd, vaddr_t buf_va, size_t len, int flags,
                       vaddr_t dest_va, uint32_t addrlen)
{
    (void)flags;
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    struct sockaddr_in dest;
    const struct sockaddr_in *dest_ptr = NULL;
    if (dest_va != 0 && addrlen >= sizeof(dest)) {
        if (!copy_from_user(p->root_pt, &dest, dest_va, sizeof(dest))) {
            return -EFAULT;
        }
        dest_ptr = &dest;
    }
    if (len == 0) {
        return 0;
    }
    if (len > 4096) {
        len = 4096;
    }
    uint8_t *kbuf = (uint8_t *)kmalloc(len);
    if (!copy_from_user(p->root_pt, kbuf, buf_va, len)) {
        kfree(kbuf);
        return -EFAULT;
    }
    ssize_t n = net_socket_sendto(f->vnode, kbuf, len, dest_ptr);
    kfree(kbuf);
    return (long)n;
}

static long sys_recvfrom(int fd, vaddr_t buf_va, size_t len, int flags,
                         vaddr_t src_va, vaddr_t addrlen_va)
{
    (void)flags;
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (len == 0) {
        return 0;
    }
    if (len > 4096) {
        len = 4096;
    }
    uint8_t *kbuf = (uint8_t *)kmalloc(len);
    struct sockaddr_in src;
    memset(&src, 0, sizeof(src));
    ssize_t n = net_socket_recvfrom(f->vnode, kbuf, len, &src);
    if (n > 0) {
        if (!copy_to_user(p->root_pt, buf_va, kbuf, (size_t)n)) {
            kfree(kbuf);
            return -EFAULT;
        }
    }
    kfree(kbuf);
    if (n >= 0 && src_va != 0 && addrlen_va != 0) {
        uint32_t ulen = 0;
        if (copy_from_user(p->root_pt, &ulen, addrlen_va, sizeof(ulen))) {
            uint32_t copy_len = ulen < sizeof(src) ? ulen : (uint32_t)sizeof(src);
            copy_to_user(p->root_pt, src_va, &src, copy_len);
            uint32_t full_len = (uint32_t)sizeof(src);
            copy_to_user(p->root_pt, addrlen_va, &full_len, sizeof(full_len));
        }
    }
    return (long)n;
}

static long sys_getsockname_common(int fd, vaddr_t addr_va, vaddr_t addrlen_va, bool peer)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    struct sockaddr_in addr;
    int err = peer ? net_socket_getpeername(f->vnode, &addr)
                   : net_socket_getsockname(f->vnode, &addr);
    if (err != 0) {
        return err;
    }
    if (addr_va != 0 && addrlen_va != 0) {
        uint32_t ulen = 0;
        if (!copy_from_user(p->root_pt, &ulen, addrlen_va, sizeof(ulen))) {
            return -EFAULT;
        }
        uint32_t copy_len = ulen < sizeof(addr) ? ulen : (uint32_t)sizeof(addr);
        if (!copy_to_user(p->root_pt, addr_va, &addr, copy_len)) {
            return -EFAULT;
        }
        uint32_t full_len = (uint32_t)sizeof(addr);
        copy_to_user(p->root_pt, addrlen_va, &full_len, sizeof(full_len));
    }
    return 0;
}

static long sys_shutdown(int fd, int how)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    return net_socket_shutdown(f->vnode, how);
}

void syscall_dispatch(struct trap_frame *f)
{
    long sysno = (long)f->a7;
    long ret = -ENOSYS;

    switch (sysno) {
    case SYS_getcwd:
        ret = sys_getcwd((vaddr_t)f->a0, (size_t)f->a1);
        break;
    case SYS_dup:
        ret = sys_dup((int)f->a0);
        break;
    case SYS_dup3:
        ret = sys_dup3((int)f->a0, (int)f->a1, (int)f->a2);
        break;
    case SYS_fcntl:
        ret = sys_fcntl((int)f->a0, (int)f->a1, f->a2);
        break;
    case SYS_ioctl:
        ret = sys_ioctl((int)f->a0, (unsigned long)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_mkdirat:
        ret = sys_mkdirat((int)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_unlinkat:
        ret = sys_unlinkat((int)f->a0, (vaddr_t)f->a1, (int)f->a2);
        break;
    case SYS_renameat:
    case SYS_renameat2:
        ret = sys_renameat((int)f->a0, (vaddr_t)f->a1, (int)f->a2, (vaddr_t)f->a3);
        break;
    case SYS_statfs:
    case SYS_fstatfs:
        ret = 0;
        break;
    case SYS_truncate:
        ret = sys_truncate((vaddr_t)f->a0, (int64_t)f->a1);
        break;
    case SYS_ftruncate:
        ret = sys_ftruncate((int)f->a0, (int64_t)f->a1);
        break;
    case SYS_faccessat:
    case SYS_faccessat2:
        ret = sys_faccessat((int)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_chdir:
        ret = sys_chdir((vaddr_t)f->a0);
        break;
    case SYS_fchmod:
    case SYS_fchmodat:
    case SYS_fsync:
    case SYS_fdatasync:
    case SYS_sigaltstack:
        ret = 0;
        break;
    case SYS_openat:
        ret = sys_openat((int)f->a0, (vaddr_t)f->a1, (int)f->a2);
        break;
    case SYS_close:
        ret = sys_close((int)f->a0);
        break;
    case SYS_pipe2:
        ret = sys_pipe2((vaddr_t)f->a0, (int)f->a1);
        break;
    case SYS_getdents64:
        ret = sys_getdents64((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2);
        break;
    case SYS_lseek:
        ret = sys_lseek((int)f->a0, (int64_t)f->a1, (int)f->a2);
        break;
    case SYS_read:
        ret = sys_read((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2);
        break;
    case SYS_write:
        ret = sys_write((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2);
        break;
    case SYS_readv:
        ret = sys_readv((int)f->a0, (vaddr_t)f->a1, (int)f->a2);
        break;
    case SYS_writev:
        ret = sys_writev((int)f->a0, (vaddr_t)f->a1, (int)f->a2);
        break;
    case SYS_pread64:
        ret = sys_pread64((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2, (int64_t)f->a3);
        break;
    case SYS_pwrite64:
        ret = sys_pwrite64((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2, (int64_t)f->a3);
        break;
    case SYS_pselect6:
        ret = sys_pselect6((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2, (vaddr_t)f->a3, (vaddr_t)f->a4);
        break;
    case SYS_ppoll:
        ret = sys_ppoll((vaddr_t)f->a0, (size_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_readlinkat:
        ret = sys_readlinkat((int)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_newfstatat:
        ret = sys_newfstatat((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2, (int)f->a3);
        break;
    case SYS_fstat:
        ret = sys_fstat((int)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_exit:
        proc_exit_thread((int)f->a0);
        break;
    case SYS_exit_group:
        proc_exit_group((int)f->a0);
        break;
    case SYS_set_tid_address:
        proc_current()->clear_child_tid = (vaddr_t)f->a0;
        ret = (long)proc_current()->pid;
        break;
    case SYS_futex:
        ret = sys_futex((vaddr_t)f->a0, (int)f->a1, (uint32_t)f->a2, (vaddr_t)f->a3);
        break;
    case SYS_nanosleep:
        ret = sys_nanosleep((vaddr_t)f->a0);
        break;
    case SYS_clock_gettime:
        ret = sys_clock_gettime((vaddr_t)f->a1);
        break;
    case SYS_clock_nanosleep:
        ret = sys_nanosleep((vaddr_t)f->a2);
        break;
    case SYS_sched_getaffinity:
        ret = sys_sched_getaffinity((size_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_sched_yield:
        proc_yield();
        ret = 0;
        break;
    case SYS_kill:
        ret = proc_send_signal((int)f->a0, (int)f->a1, false);
        break;
    case SYS_tkill:
        ret = proc_send_signal((int)f->a0, (int)f->a1, true);
        break;
    case SYS_tgkill:
        ret = proc_send_signal((int)f->a1, (int)f->a2, true);
        break;
    case SYS_rt_sigaction:
        ret = sys_rt_sigaction((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_rt_sigprocmask:
        ret = sys_rt_sigprocmask((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_rt_sigpending: {
        uint64_t pend = proc_current()->sig_pending;
        ret = copy_to_user(proc_current()->root_pt, (vaddr_t)f->a0, &pend, sizeof(pend)) ? 0 : -EFAULT;
        break;
    }
    case SYS_rt_sigsuspend:
        proc_yield();
        ret = -EINTR;
        break;
    case SYS_rt_sigreturn:
        signal_return(f);
        return;
    case SYS_setgid:
    case SYS_setuid:
        ret = 0;
        break;
    case SYS_getresuid:
    case SYS_getresgid: {
        uint32_t zero = 0;
        paddr_t pt = proc_current()->root_pt;
        if (f->a0) copy_to_user(pt, (vaddr_t)f->a0, &zero, sizeof(zero));
        if (f->a1) copy_to_user(pt, (vaddr_t)f->a1, &zero, sizeof(zero));
        if (f->a2) copy_to_user(pt, (vaddr_t)f->a2, &zero, sizeof(zero));
        ret = 0;
        break;
    }
    case SYS_times: {
        uint64_t z[4] = {0, 0, 0, 0};
        if (f->a0) copy_to_user(proc_current()->root_pt, (vaddr_t)f->a0, z, sizeof(z));
        ret = (long)timer_ticks();
        break;
    }
    case SYS_setpgid:
        ret = proc_setpgid((int)f->a0, (int)f->a1);
        break;
    case SYS_getpgid:
        ret = proc_getpgid((int)f->a0);
        break;
    case SYS_getsid:
        ret = proc_getsid((int)f->a0);
        break;
    case SYS_setsid:
        ret = proc_setsid();
        break;
    case SYS_uname:
        ret = sys_uname((vaddr_t)f->a0);
        break;
    case SYS_getrusage: {
        uint8_t zero[144];
        memset(zero, 0, sizeof(zero));
        ret = copy_to_user(proc_current()->root_pt, (vaddr_t)f->a1, zero, sizeof(zero)) ? 0 : -EFAULT;
        break;
    }
    case SYS_umask:
        ret = (long)proc_umask((uint32_t)f->a0);
        break;
    case SYS_gettimeofday:
        ret = sys_gettimeofday((vaddr_t)f->a0);
        break;
    case SYS_getpid:
        ret = (long)proc_current()->tgid;
        break;
    case SYS_gettid:
        ret = (long)proc_current()->pid;
        break;
    case SYS_socket:
        ret = sys_socket((int)f->a0, (int)f->a1, (int)f->a2);
        break;
    case SYS_bind:
        ret = sys_bind((int)f->a0, (vaddr_t)f->a1, (uint32_t)f->a2);
        break;
    case SYS_listen:
        ret = sys_listen((int)f->a0, (int)f->a1);
        break;
    case SYS_accept:
    case SYS_accept4:
        ret = sys_accept((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_connect:
        ret = sys_connect((int)f->a0, (vaddr_t)f->a1, (uint32_t)f->a2);
        break;
    case SYS_getsockname:
        ret = sys_getsockname_common((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2, false);
        break;
    case SYS_getpeername:
        ret = sys_getsockname_common((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2, true);
        break;
    case SYS_sendto:
        ret = sys_sendto((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2,
                         (int)f->a3, (vaddr_t)f->a4, (uint32_t)f->a5);
        break;
    case SYS_recvfrom:
        ret = sys_recvfrom((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2,
                           (int)f->a3, (vaddr_t)f->a4, (vaddr_t)f->a5);
        break;
    case SYS_setsockopt:
    case SYS_getsockopt:
        ret = 0;
        break;
    case SYS_shutdown:
        ret = sys_shutdown((int)f->a0, (int)f->a1);
        break;
    case SYS_getppid:
        ret = (long)proc_current()->parent_pid;
        break;
    case SYS_getuid:
    case SYS_geteuid:
    case SYS_getgid:
    case SYS_getegid:
        ret = 0;
        break;
    case SYS_brk:
        ret = sys_brk((vaddr_t)f->a0);
        break;
    case SYS_munmap:
        ret = sys_munmap((vaddr_t)f->a0, (size_t)f->a1);
        break;
    case SYS_clone:
        ret = proc_clone(f, f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2, f->a3, (vaddr_t)f->a4);
        break;
    case SYS_execve:
        ret = sys_execve(f, (vaddr_t)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        if (ret == 0) {
            return;
        }
        break;
    case SYS_mmap:
        ret = sys_mmap((vaddr_t)f->a0, (size_t)f->a1, (int)f->a2, (int)f->a3, (int)f->a4, (int64_t)f->a5);
        break;
    case SYS_mprotect:
        ret = sys_mprotect((vaddr_t)f->a0, (size_t)f->a1, (int)f->a2);
        break;
    case SYS_madvise:
    case SYS_membarrier:
    case SYS_prlimit64:
        ret = 0;
        break;
    case SYS_getrandom:
        ret = sys_getrandom((vaddr_t)f->a0, (size_t)f->a1);
        break;
    case SYS_wait4:
        ret = sys_wait4((int)f->a0, (vaddr_t)f->a1, (int)f->a2);
        break;
    case SYS_vos_spawn:
        ret = sys_vos_spawn_common((vaddr_t)f->a0, (vaddr_t)f->a1, 0);
        break;
    case SYS_vos_spawn_ex:
        ret = sys_vos_spawn_common((vaddr_t)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    default:
        printf("[SYSCALL] unimplemented sysno=%ld (pid=%d, sepc=%lx)\n",
               sysno, proc_current()->pid, f->sepc);
        ret = -ENOSYS;
        break;
    }

    f->a0 = (uint64_t)ret;
}
