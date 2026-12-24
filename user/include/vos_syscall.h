// FILE: user/vos_syscall.h
// Minimal Linux-aligned user-space syscall wrappers (pre-musl bootstrap), RISC-V and AArch64

#pragma once

typedef unsigned long uint64_t;
typedef signed long   int64_t;
typedef unsigned int  uint32_t;
typedef signed int    int32_t;
typedef uint64_t      size_t;

#define SYS_openat          56
#define SYS_close           57
#define SYS_lseek           62
#define SYS_read            63
#define SYS_write           64
#define SYS_writev          66
#define SYS_fstat           80
#define SYS_exit            93
#define SYS_clock_gettime   113
#define SYS_sched_yield     124
#define SYS_getpid          172
#define SYS_brk             214
#define SYS_munmap          215
#define SYS_mmap            222
#define SYS_wait4           260
#define SYS_vos_spawn       400

#define AT_FDCWD      (-100)
#define O_RDONLY      00000000
#define O_WRONLY      00000001
#define O_RDWR        00000002
#define O_CREAT       00000100
#define O_TRUNC       00001000
#define SEEK_SET      0
#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define MAP_PRIVATE   0x02
#define MAP_ANONYMOUS 0x20

struct iovec {
    const void *iov_base;
    size_t iov_len;
};

struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime;
    int64_t  st_atime_nsec;
    int64_t  st_mtime;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime;
    int64_t  st_ctime_nsec;
    uint32_t __unused[2];
};

static inline long syscall6(long sysno, long a0, long a1, long a2, long a3, long a4, long a5)
{
#if defined(__aarch64__)
    register long r_a0 __asm__("x0") = a0;
    register long r_a1 __asm__("x1") = a1;
    register long r_a2 __asm__("x2") = a2;
    register long r_a3 __asm__("x3") = a3;
    register long r_a4 __asm__("x4") = a4;
    register long r_a5 __asm__("x5") = a5;
    register long r_nr __asm__("x8") = sysno;
#define VOS_SYSCALL_INSN "svc #0"
#else
    register long r_a0 __asm__("a0") = a0;
    register long r_a1 __asm__("a1") = a1;
    register long r_a2 __asm__("a2") = a2;
    register long r_a3 __asm__("a3") = a3;
    register long r_a4 __asm__("a4") = a4;
    register long r_a5 __asm__("a5") = a5;
    register long r_nr __asm__("a7") = sysno;
#define VOS_SYSCALL_INSN "ecall"
#endif
    __asm__ __volatile__(
        VOS_SYSCALL_INSN
        : "+r"(r_a0)
        : "r"(r_a1), "r"(r_a2), "r"(r_a3), "r"(r_a4), "r"(r_a5), "r"(r_nr)
        : "memory"
    );
    return r_a0;
}

static inline long sys_write(int fd, const void *buf, size_t len)
{
    return syscall6(SYS_write, fd, (long)buf, (long)len, 0, 0, 0);
}

static inline long sys_read(int fd, void *buf, size_t len)
{
    return syscall6(SYS_read, fd, (long)buf, (long)len, 0, 0, 0);
}

static inline long sys_openat(int dirfd, const char *path, int flags, int mode)
{
    return syscall6(SYS_openat, dirfd, (long)path, flags, mode, 0, 0);
}

static inline long sys_close(int fd)
{
    return syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
}

static inline long sys_lseek(int fd, int64_t offset, int whence)
{
    return syscall6(SYS_lseek, fd, offset, whence, 0, 0, 0);
}

static inline long sys_writev(int fd, const struct iovec *iov, int iovcnt)
{
    return syscall6(SYS_writev, fd, (long)iov, iovcnt, 0, 0, 0);
}

static inline long sys_fstat(int fd, struct linux_stat *st)
{
    return syscall6(SYS_fstat, fd, (long)st, 0, 0, 0, 0);
}

static inline long sys_brk(uint64_t addr)
{
    return syscall6(SYS_brk, (long)addr, 0, 0, 0, 0, 0);
}

static inline long sys_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off)
{
    return syscall6(SYS_mmap, (long)addr, (long)len, prot, flags, fd, off);
}

static inline long sys_munmap(void *addr, size_t len)
{
    return syscall6(SYS_munmap, (long)addr, (long)len, 0, 0, 0, 0);
}

static inline long sys_clock_gettime(int clk_id, struct timespec *tp)
{
    return syscall6(SYS_clock_gettime, clk_id, (long)tp, 0, 0, 0, 0);
}

static inline long sys_getpid(void)
{
    return syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0);
}

static inline long sys_sched_yield(void)
{
    return syscall6(SYS_sched_yield, 0, 0, 0, 0, 0, 0);
}

static inline long sys_vos_spawn(const char *path, const char *const *argv)
{
    return syscall6(SYS_vos_spawn, (long)path, (long)argv, 0, 0, 0, 0);
}

static inline long sys_wait4(int pid, int32_t *wstatus)
{
    return syscall6(SYS_wait4, pid, (long)wstatus, 0, 0, 0, 0);
}

static inline void sys_exit(int code)
{
    syscall6(SYS_exit, code, 0, 0, 0, 0, 0);
    for (;;) {
    }
}

static inline void write_str(const char *s)
{
    size_t len = 0;
    while (s[len]) {
        len++;
    }
    sys_write(1, s, len);
}
