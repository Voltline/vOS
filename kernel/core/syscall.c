// FILE: kernel/syscall.c
// OpenSBI ecall wrappers and Linux-aligned RISC-V user syscall dispatcher

#include "syscall.h"
#include "kernel.h"
#include "mm.h"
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
    const char *cwd = (p->cwd[0] != '\0') ? p->cwd : "/";
    return vfs_normalize_path(cwd, raw, out_norm, out_size);
}

static long sys_getcwd(vaddr_t buf_va, size_t size)
{
    struct process *p = proc_current();
    const char *cwd = (p->cwd[0] != '\0') ? p->cwd : "/";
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
    strcpy(p->cwd, norm);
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
        const char *cwd = (p->cwd[0] != '\0') ? p->cwd : "/";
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

    int fd = proc_fd_alloc(p, f);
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

static long sys_dup3(int oldfd, int newfd)
{
    if (oldfd == newfd) {
        return -EINVAL;
    }
    return proc_fd_dup2(proc_current(), oldfd, newfd);
}

static long sys_pipe2(vaddr_t pipefd_va)
{
    struct process *p = proc_current();
    struct file *rf = NULL;
    struct file *wf = NULL;
    int err = vfs_pipe(&rf, &wf);
    if (err != 0) {
        return err;
    }

    int rfd = proc_fd_alloc(p, rf);
    if (rfd < 0) {
        vfs_close(rf);
        vfs_close(wf);
        return rfd;
    }
    int wfd = proc_fd_alloc(p, wf);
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

static long sys_ioctl(int fd)
{
    struct file *f = proc_fd_get(proc_current(), fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode && f->vnode->type == VNODE_CHARDEV) {
        return 0;
    }
    return -ENOTTY;
}

static long sys_brk(vaddr_t new_brk)
{
    struct process *p = proc_current();
    if (new_brk == 0 || new_brk < p->brk_base) {
        return (long)p->brk_cur;
    }
    if (new_brk >= USER_MMAP_BASE) {
        return (long)p->brk_cur;
    }

    vaddr_t old_end = align_up(p->brk_cur, PAGE_SIZE);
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

    p->brk_cur = new_brk;
    return (long)p->brk_cur;
}

static long sys_mmap(vaddr_t addr, size_t len, int prot, int flags, int fd, int64_t offset)
{
    if (len == 0 || offset < 0 || !is_aligned((uint64_t)offset, PAGE_SIZE)) {
        return -EINVAL;
    }

    struct process *p = proc_current();
    struct file *backed = NULL;
    if (!(flags & MAP_ANONYMOUS)) {
        // Support MAP_PRIVATE file-backed mappings (e.g. LLVM MemoryBuffer);
        // reject MAP_SHARED file mappings so LLVM FileOutputBuffer falls back cleanly to write().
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
    // Sv39 leaf PTEs must have at least one of R/W/X; for PROT_NONE guard
    // reservations (e.g. musl mallocng), map R/W until mprotect updates it.
    if ((pte_flags & (PTE_R | PTE_W | PTE_X)) == 0) {
        pte_flags |= PTE_R | PTE_W;
    }

    vaddr_t base;
    if ((flags & MAP_FIXED) && addr != 0) {
        if (!is_aligned(addr, PAGE_SIZE)) {
            return -EINVAL;
        }
        base = addr;
    } else {
        if (p->mmap_next + aligned_len >= USER_STACK_TOP - USER_STACK_SIZE) {
            return -ENOMEM;
        }
        base = p->mmap_next;
        p->mmap_next += aligned_len;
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
    return (long)base;
}

static long sys_mprotect(vaddr_t addr, size_t len, int prot)
{
    if (!is_aligned(addr, PAGE_SIZE)) {
        return -EINVAL;
    }
    struct process *p = proc_current();
    size_t aligned_len = align_up(len, PAGE_SIZE);

    uint64_t pte_flags = PTE_U;
    if (prot & PROT_READ)  pte_flags |= PTE_R;
    if (prot & PROT_WRITE) pte_flags |= PTE_W;
    if (prot & PROT_EXEC)  pte_flags |= PTE_X;
    if ((pte_flags & (PTE_R | PTE_W | PTE_X)) == 0) {
        pte_flags |= PTE_R;
    }

    for (size_t off = 0; off < aligned_len; off += PAGE_SIZE) {
        paddr_t pa = 0;
        uint64_t old_flags = 0;
        if (vmm_translate(p->root_pt, addr + off, &pa, &old_flags) && (old_flags & PTE_U)) {
            vmm_map_page(p->root_pt, addr + off, pa, pte_flags);
        }
    }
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
    size_t aligned_len = align_up(len, PAGE_SIZE);
    for (size_t off = 0; off < aligned_len; off += PAGE_SIZE) {
        paddr_t pa = 0;
        uint64_t flags = 0;
        if (vmm_translate(p->root_pt, addr + off, &pa, &flags) && (flags & PTE_U)) {
            vmm_unmap_page(p->root_pt, addr + off);
            free_page(pa);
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

static long sys_wait4(int pid, vaddr_t wstatus_va)
{
    int exit_code = 0;
    int child_pid = proc_wait(pid, &exit_code);
    if (child_pid < 0) {
        return child_pid;
    }
    if (wstatus_va != 0) {
        int32_t wstatus = (exit_code & 0xff) << 8;
        if (!copy_to_user(proc_current()->root_pt, wstatus_va, &wstatus, sizeof(wstatus))) {
            return -EFAULT;
        }
    }
    return child_pid;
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
        ret = sys_dup3((int)f->a0, (int)f->a1);
        break;
    case SYS_fcntl:
        ret = 0;
        break;
    case SYS_ioctl:
        ret = sys_ioctl((int)f->a0);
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
    case SYS_truncate:
        ret = sys_truncate((vaddr_t)f->a0, (int64_t)f->a1);
        break;
    case SYS_ftruncate:
        ret = sys_ftruncate((int)f->a0, (int64_t)f->a1);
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
        ret = sys_pipe2((vaddr_t)f->a0);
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
    case SYS_newfstatat:
        ret = sys_newfstatat((int)f->a0, (vaddr_t)f->a1, (vaddr_t)f->a2, (int)f->a3);
        break;
    case SYS_fstat:
        ret = sys_fstat((int)f->a0, (vaddr_t)f->a1);
        break;
    case SYS_exit:
    case SYS_exit_group:
        proc_exit((int)f->a0);
        break;
    case SYS_set_tid_address:
        ret = (long)proc_current()->pid;
        break;
    case SYS_clock_gettime:
        ret = sys_clock_gettime((vaddr_t)f->a1);
        break;
    case SYS_sched_yield:
        proc_yield();
        ret = 0;
        break;
    case SYS_rt_sigaction:
    case SYS_rt_sigprocmask:
        ret = 0;
        break;
    case SYS_uname:
        ret = sys_uname((vaddr_t)f->a0);
        break;
    case SYS_getpid:
    case SYS_gettid:
        ret = (long)proc_current()->pid;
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
    case SYS_mmap:
        ret = sys_mmap((vaddr_t)f->a0, (size_t)f->a1, (int)f->a2, (int)f->a3, (int)f->a4, (int64_t)f->a5);
        break;
    case SYS_mprotect:
        ret = sys_mprotect((vaddr_t)f->a0, (size_t)f->a1, (int)f->a2);
        break;
    case SYS_madvise:
        ret = 0;
        break;
    case SYS_wait4:
        ret = sys_wait4((int)f->a0, (vaddr_t)f->a1);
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
