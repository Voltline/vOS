// FILE: kernel/syscall.c
// OpenSBI ecall wrappers and Linux-aligned RISC-V user syscall dispatcher

#include "syscall.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "trap.h"
#include "tty.h"
#include "vfs.h"

#define SYS_PATH_MAX   256
#define SYS_IO_BUF_MAX 4096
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

// ===== Time =====

static uint64_t realtime_offset_ns = 0; // Wall-clock time at boot

static uint64_t monotonic_ns(void)
{
    return read_time() * (1000000000UL / TIMEBASE_HZ);
}

static uint64_t clock_ns(int clock_id)
{
    switch (clock_id) {
    case 0: // CLOCK_REALTIME
    case 5: // CLOCK_REALTIME_COARSE
        if (realtime_offset_ns == 0) {
            // Goldfish RTC: reading the low word latches the high word.
            volatile uint32_t *rtc = (volatile uint32_t *)MMIO_VA(0x00101000UL);
            uint64_t lo = rtc[0];
            uint64_t hi = rtc[1];
            realtime_offset_ns = ((hi << 32) | lo) - monotonic_ns();
        }
        return realtime_offset_ns + monotonic_ns();
    case 2:   // CLOCK_PROCESS_CPUTIME_ID
    case 3: { // CLOCK_THREAD_CPUTIME_ID
        const struct proc_group *g = proc_current()->group;
        return (g->utime + g->stime) * 10000000UL;
    }
    default:
        return monotonic_ns();
    }
}

// Read a timespec as nanoseconds. Returns 0, -EFAULT, or -EINVAL.
static int read_timespec(vaddr_t va, uint64_t *out_ns)
{
    struct timespec ts;
    if (!copy_from_user(proc_current()->root_pt, &ts, va, sizeof(ts))) {
        return -EFAULT;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
        return -EINVAL;
    }
    uint64_t sec = (uint64_t)ts.tv_sec < 0xffffffffUL ? (uint64_t)ts.tv_sec : 0xffffffffUL;
    *out_ns = sec * 1000000000UL + (uint64_t)ts.tv_nsec;
    return 0;
}

// Convert a relative timeout to a tick deadline (never 0). A restarted syscall keeps its
// original deadline, so stopping and continuing a process does not extend its sleep.
static uint64_t deadline_after(uint64_t ns)
{
    struct process *p = proc_current();
    if (!p->restarting) {
        p->restart_deadline = (monotonic_ns() + ns + 9999999UL) / 10000000UL;
    }
    return p->restart_deadline;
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
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }
    size_t cap = (count < 1024) ? count : 1024;
    uint8_t kbuf[1024];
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

// Read into user memory. Files are read until `count` is satisfied; pipes, terminals, and
// sockets return whatever a single operation yields.
static long read_common(int fd, vaddr_t buf_va, size_t count, bool positioned, size_t offset)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (positioned && f->vnode->type != VNODE_FILE) {
        return -ESPIPE;
    }
    if (count == 0) {
        return 0;
    }
    size_t buf_size = count < SYS_IO_BUF_MAX ? count : SYS_IO_BUF_MAX;
    uint8_t *kbuf = (uint8_t *)kmalloc(buf_size);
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
    kfree(kbuf);
    return total > 0 ? (long)total : err;
}

static long write_common(int fd, vaddr_t buf_va, size_t count, bool positioned, size_t offset)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (positioned && f->vnode->type != VNODE_FILE) {
        return -ESPIPE;
    }
    if (count == 0) {
        return 0;
    }
    size_t buf_size = count < SYS_IO_BUF_MAX ? count : SYS_IO_BUF_MAX;
    uint8_t *kbuf = (uint8_t *)kmalloc(buf_size);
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
    kfree(kbuf);
    if (err == -EPIPE) {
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
    for (;;) {
        uint64_t generation = proc_poll_generation();
        int ready = scan(arg);
        if (ready != 0) {
            return ready;
        }
        int err = proc_poll_sleep(generation, deadline);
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
        *deadline = ns == 0 ? 1 : deadline_after(ns); // Tick 1 is always in the past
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
            struct file *f = proc_fd_get(proc_current(), a->fds[i].fd);
            a->fds[i].revents = f ? vfs_poll_events(f, a->fds[i].events) : POLLNVAL;
        }
        ready += a->fds[i].revents != 0;
    }
    return ready;
}

static long sys_ppoll(vaddr_t fds_va, size_t nfds, vaddr_t tmo_va, vaddr_t mask_va)
{
    if (nfds > 1024) {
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

struct select_args {
    int nfds;
    uint64_t in[3]; // read, write, except
    uint64_t out[3];
};

static int select_scan(void *arg)
{
    struct select_args *a = (struct select_args *)arg;
    int ready = 0;
    a->out[0] = a->out[1] = a->out[2] = 0;
    for (int fd = 0; fd < a->nfds; fd++) {
        uint64_t bit = 1UL << fd;
        if (!((a->in[0] | a->in[1] | a->in[2]) & bit)) {
            continue;
        }
        struct file *f = proc_fd_get(proc_current(), fd);
        if (!f) {
            return -EBADF;
        }
        short rev = vfs_poll_events(f, POLLIN | POLLOUT);
        if ((a->in[0] & bit) && (rev & (POLLIN | POLLHUP | POLLERR))) {
            a->out[0] |= bit;
            ready++;
        }
        if ((a->in[1] & bit) && (rev & (POLLOUT | POLLERR))) {
            a->out[1] |= bit;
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
    struct select_args args = {.nfds = nfds < PROC_MAX_FDS ? nfds : PROC_MAX_FDS};
    for (int i = 0; i < 3; i++) {
        if (set_vas[i] && !copy_from_user(p->root_pt, &args.in[i], set_vas[i], sizeof(uint64_t))) {
            return -EFAULT;
        }
    }
    uint64_t sigarg[2] = {0, 0}; // {mask pointer, size}
    if (sig_va && !copy_from_user(p->root_pt, sigarg, sig_va, sizeof(sigarg))) {
        return -EFAULT;
    }
    uint64_t deadline;
    long ret = parse_poll_args(tmo_va, sigarg[0], &deadline);
    if (ret == 0) {
        ret = poll_wait(select_scan, &args, deadline);
    }
    if (ret >= 0) {
        for (int i = 0; i < 3; i++) {
            if (set_vas[i] && !copy_to_user(p->root_pt, set_vas[i], &args.out[i], sizeof(uint64_t))) {
                return -EFAULT;
            }
        }
    }
    return ret;
}

static long sys_gettimeofday(vaddr_t tv_va)
{
    if (!tv_va) {
        return 0;
    }
    uint64_t ns = clock_ns(0);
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
        vmm_unmap_user_range(p->root_pt, new_end, old_end - new_end, g->live > 1);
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
        if (!is_aligned(addr, PAGE_SIZE) || addr >= USER_STACK_TOP ||
            aligned_len > USER_STACK_TOP - addr) {
            spin_unlock(&g->lock);
            return -EINVAL;
        }
        // Replace any existing mapping; the pages must not keep their old contents.
        vmm_unmap_user_range(p->root_pt, addr, aligned_len, g->live > 1);
        base = addr;
    } else {
        if (aligned_len >= USER_STACK_TOP || g->mmap_next + aligned_len >= USER_STACK_TOP - USER_STACK_SIZE) {
            spin_unlock(&g->lock);
            return -ENOMEM;
        }
        base = g->mmap_next;
        g->mmap_next += aligned_len;
    }

    for (size_t off = 0; off < aligned_len; off += PAGE_SIZE) {
        vmm_map_page(p->root_pt, base + off, alloc_page(), pte_flags);
    }
    spin_unlock(&g->lock);

    // Fill file mappings without holding the spinlock: file reads may sleep.
    for (size_t off = 0; backed && off < len; off += PAGE_SIZE) {
        paddr_t pa = 0;
        size_t chunk = (len - off < PAGE_SIZE) ? len - off : PAGE_SIZE;
        if (!vmm_translate(p->root_pt, base + off, &pa, NULL) ||
            vfs_pread(backed, (void *)(uintptr_t)pa, chunk, (size_t)offset + off) <= 0) {
            break;
        }
    }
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
    if (g->live > 1) {
        smp_tlb_shootdown();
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
    if (!is_aligned(addr, PAGE_SIZE) || len == 0 || addr >= USER_STACK_TOP ||
        len > USER_STACK_TOP - addr) {
        return -EINVAL;
    }

    struct process *p = proc_current();
    struct proc_group *g = p->group;
    size_t aligned_len = align_up(len, PAGE_SIZE);
    spin_lock(&g->lock);
    vmm_unmap_user_range(p->root_pt, addr, aligned_len, g->live > 1);
    spin_unlock(&g->lock);
    return 0;
}

static long sys_futex(struct trap_frame *f)
{
    vaddr_t uaddr = f->a0;
    int op = (int)f->a1;
    uint32_t val = (uint32_t)f->a2;
    vaddr_t timeout_va = f->a3;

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
            if ((op & FUTEX_CMD_MASK) == FUTEX_WAIT_BITSET) { // Absolute timeout
                uint64_t now = clock_ns((op & FUTEX_CLOCK_REALTIME) ? 0 : 1);
                ns = ns > now ? ns - now : 0;
            }
            deadline = deadline_after(ns);
        }
        long ret = proc_futex_wait(uaddr, val, deadline);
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
        if (cur != (uint32_t)f->a5) {
            return -EAGAIN;
        }
        return proc_futex_requeue(uaddr, f->a4, (int)val, (int)f->a3);
    }
    case FUTEX_REQUEUE:
        return proc_futex_requeue(uaddr, f->a4, (int)val, (int)f->a3);
    default:
        return -ENOSYS;
    }
}

static long sys_clock_nanosleep(int clock_id, int flags, vaddr_t req_va, vaddr_t rem_va)
{
    bool absolute = (flags & 1) != 0; // TIMER_ABSTIME
    uint64_t ns = 0;
    int err = read_timespec(req_va, &ns);
    if (err != 0) {
        return err;
    }
    if (absolute) {
        uint64_t now = clock_ns(clock_id);
        ns = ns > now ? ns - now : 0;
    }
    if (ns == 0) {
        proc_yield();
        return 0;
    }
    uint64_t deadline = deadline_after(ns);
    int why;
    do {
        why = proc_sleep(&proc_current()->wake_tick, NULL, deadline, true);
    } while (why == 0);
    if (why == -ETIMEDOUT) {
        return 0;
    }
    if (rem_va != 0 && !absolute) {
        uint64_t end = deadline * 10000000UL;
        uint64_t now = monotonic_ns();
        uint64_t left = end > now ? end - now : 0;
        struct timespec rem = {(int64_t)(left / 1000000000UL), (int64_t)(left % 1000000000UL)};
        if (!copy_to_user(proc_current()->root_pt, rem_va, &rem, sizeof(rem))) {
            return -EFAULT;
        }
    }
    return -ERESTARTNOHAND;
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

static long sys_sigaltstack(struct trap_frame *f, vaddr_t new_va, vaddr_t old_va)
{
    struct {
        uint64_t sp;
        int32_t flags;
        uint32_t pad;
        uint64_t size;
    } ss;
    struct process *p = proc_current();
    bool active = p->altstack_size != 0 && f->sp > p->altstack_sp &&
                  f->sp - p->altstack_sp <= p->altstack_size;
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

struct linux_itimerval {
    int64_t interval_sec, interval_usec;
    int64_t value_sec, value_usec;
};

static long sys_itimer(int which, vaddr_t new_va, vaddr_t old_va)
{
    if (which != 0) { // Only ITIMER_REAL
        return -EINVAL;
    }
    struct process *p = proc_current();
    struct proc_group *g = p->group;
    struct linux_itimerval nv;
    if (new_va != 0) {
        if (!copy_from_user(p->root_pt, &nv, new_va, sizeof(nv))) {
            return -EFAULT;
        }
        if (nv.interval_sec < 0 || nv.value_sec < 0 || (uint64_t)nv.interval_usec >= 1000000UL ||
            (uint64_t)nv.value_usec >= 1000000UL) {
            return -EINVAL;
        }
    }
    uint64_t now = timer_ticks();
    uint64_t left = g->itimer_deadline > now ? g->itimer_deadline - now : 0;
    struct linux_itimerval ov = {
        (int64_t)(g->itimer_interval / 100), (int64_t)(g->itimer_interval % 100 * 10000),
        (int64_t)(left / 100), (int64_t)(left % 100 * 10000),
    };
    if (old_va != 0 && !copy_to_user(p->root_pt, old_va, &ov, sizeof(ov))) {
        return -EFAULT;
    }
    if (new_va != 0) {
        uint64_t value = (uint64_t)nv.value_sec * 100 + ((uint64_t)nv.value_usec + 9999) / 10000;
        g->itimer_interval = (uint64_t)nv.interval_sec * 100 + ((uint64_t)nv.interval_usec + 9999) / 10000;
        g->itimer_deadline = value ? now + value + 1 : 0;
    }
    return 0;
}

static long sys_clock_gettime(int clock_id, vaddr_t tp_va)
{
    if (clock_id < 0 || clock_id > 7) {
        return -EINVAL;
    }
    uint64_t ns = clock_ns(clock_id);
    struct timespec ts = {(int64_t)(ns / 1000000000UL), (int64_t)(ns % 1000000000UL)};
    return copy_to_user(proc_current()->root_pt, tp_va, &ts, sizeof(ts)) ? 0 : -EFAULT;
}

static long sys_getrusage(int who, vaddr_t ru_va)
{
    const struct proc_group *g = proc_current()->group;
    uint64_t ut = who == -1 ? g->cutime : g->utime;
    uint64_t st = who == -1 ? g->cstime : g->stime;
    int64_t ru[18] = {
        (int64_t)(ut / 100), (int64_t)(ut % 100 * 10000),
        (int64_t)(st / 100), (int64_t)(st % 100 * 10000),
    };
    return copy_to_user(proc_current()->root_pt, ru_va, ru, sizeof(ru)) ? 0 : -EFAULT;
}

static long sys_times(vaddr_t tms_va)
{
    const struct proc_group *g = proc_current()->group;
    uint64_t t[4] = {g->utime, g->stime, g->cutime, g->cstime};
    if (tms_va != 0 && !copy_to_user(proc_current()->root_pt, tms_va, t, sizeof(t))) {
        return -EFAULT;
    }
    return (long)timer_ticks();
}

static long sys_getrlimit(int resource, vaddr_t old_va)
{
    uint64_t lim[2] = {~0UL, ~0UL};
    if (resource == 3) { // RLIMIT_STACK
        lim[0] = lim[1] = USER_STACK_SIZE;
    } else if (resource == 6) { // RLIMIT_NPROC
        lim[0] = lim[1] = PROC_MAX - SMP_MAX_HARTS;
    } else if (resource == 7) { // RLIMIT_NOFILE
        lim[0] = lim[1] = PROC_MAX_FDS;
    }
    if (old_va != 0 && !copy_to_user(proc_current()->root_pt, old_va, lim, sizeof(lim))) {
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

// ===== POSIX Socket Syscalls =====

static long sys_socket(int domain, int type, int protocol)
{
    int err = 0;
    struct vnode *vn = net_socket_create(domain, type, protocol, &err);
    if (!vn) {
        return err;
    }
    uint8_t fd_flags = (type & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
    struct file *f = vfs_file_from_vnode(vn, O_RDWR | (type & O_NONBLOCK));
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

static long sys_accept(int fd, vaddr_t addr_va, vaddr_t addrlen_va, int flags)
{
    struct process *p = proc_current();
    struct file *f = proc_fd_get(p, fd);
    if (!f) {
        return -EBADF;
    }
    struct sockaddr_in peer;
    int err = 0;
    struct vnode *child_vn = net_socket_accept(f->vnode, &peer, (f->flags & O_NONBLOCK) != 0, &err);
    if (!child_vn) {
        return err;
    }
    struct file *cf = vfs_file_from_vnode(child_vn, O_RDWR | (flags & O_NONBLOCK));
    int cfd = proc_fd_alloc_flags(p, cf, (flags & SOCK_CLOEXEC) ? FD_CLOEXEC : 0);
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
    ssize_t n = net_socket_sendto(f->vnode, kbuf, len, dest_ptr,
                                  flags | ((f->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0));
    kfree(kbuf);
    if (n == -EPIPE && !(flags & MSG_NOSIGNAL)) {
        proc_send_thread_signal(p->tgid, p->pid, SIGPIPE);
    }
    return (long)n;
}

static long sys_recvfrom(int fd, vaddr_t buf_va, size_t len, int flags,
                         vaddr_t src_va, vaddr_t addrlen_va)
{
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
    ssize_t n = net_socket_recvfrom(f->vnode, kbuf, len, &src,
                                    flags | ((f->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0));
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
    case SYS_pselect6: {
        const vaddr_t sets[3] = {f->a1, f->a2, f->a3};
        ret = sys_pselect6((int)f->a0, sets, (vaddr_t)f->a4, (vaddr_t)f->a5);
        break;
    }
    case SYS_ppoll:
        ret = sys_ppoll((vaddr_t)f->a0, (size_t)f->a1, (vaddr_t)f->a2, (vaddr_t)f->a3);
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
        proc_exit_thread(((int)f->a0 & 0xff) << 8);
        break;
    case SYS_exit_group:
        proc_exit_group(((int)f->a0 & 0xff) << 8);
        break;
    case SYS_set_tid_address:
        proc_current()->clear_child_tid = (vaddr_t)f->a0;
        ret = (long)proc_current()->pid;
        break;
    case SYS_futex:
        ret = sys_futex(f);
        break;
    case SYS_nanosleep:
        ret = sys_clock_nanosleep(1, 0, (vaddr_t)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_clock_gettime:
        ret = sys_clock_gettime((int)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_clock_nanosleep:
        ret = sys_clock_nanosleep((int)f->a0, (int)f->a1, (vaddr_t)f->a2, (vaddr_t)f->a3);
        break;
    case SYS_sched_getaffinity:
        ret = sys_sched_getaffinity((size_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_sched_yield:
        proc_yield();
        ret = 0;
        break;
    case SYS_kill:
        ret = proc_send_signal((int)f->a0, (int)f->a1);
        break;
    case SYS_tkill:
        ret = proc_send_thread_signal(0, (int)f->a0, (int)f->a1);
        break;
    case SYS_tgkill:
        ret = proc_send_thread_signal((int)f->a0, (int)f->a1, (int)f->a2);
        break;
    case SYS_rt_sigaction:
        ret = sys_rt_sigaction((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_rt_sigprocmask:
        ret = sys_rt_sigprocmask((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_rt_sigpending: {
        uint64_t pend = proc_sigpending();
        ret = copy_to_user(proc_current()->root_pt, (vaddr_t)f->a0, &pend, sizeof(pend)) ? 0 : -EFAULT;
        break;
    }
    case SYS_rt_sigsuspend:
        ret = sys_rt_sigsuspend((vaddr_t)f->a0);
        break;
    case SYS_rt_sigtimedwait:
        ret = sys_rt_sigtimedwait((vaddr_t)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_sigaltstack:
        ret = sys_sigaltstack(f, (vaddr_t)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_setitimer:
        ret = sys_itimer((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2);
        break;
    case SYS_getitimer:
        ret = sys_itimer((int)f->a0, 0, (vaddr_t)f->a1);
        break;
    case SYS_waitid:
        ret = sys_waitid((int)f->a0, (int)f->a1, (vaddr_t)f->a2, (int)f->a3);
        break;
    case SYS_rt_sigreturn:
        signal_return(f);
        proc_current()->in_syscall = false;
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
    case SYS_times:
        ret = sys_times((vaddr_t)f->a0);
        break;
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
    case SYS_getrusage:
        ret = sys_getrusage((int)f->a0, (vaddr_t)f->a1);
        break;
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
        ret = sys_accept((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2,
                         sysno == SYS_accept4 ? (int)f->a3 : 0);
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
        ret = 0;
        break;
    case SYS_prlimit64:
        ret = sys_getrlimit((int)f->a1, (vaddr_t)f->a3);
        break;
    case SYS_getrandom:
        ret = sys_getrandom((vaddr_t)f->a0, (size_t)f->a1);
        break;
    case SYS_wait4:
        ret = sys_wait4((int)f->a0, (vaddr_t)f->a1, (int)f->a2, (vaddr_t)f->a3);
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
    proc_current()->restarting = false;
}
