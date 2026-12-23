// FILE: kernel/vfs.h
// Abstract Virtual File System (VFS), tmpfs, and character device interfaces

#pragma once

#include "common.h"

// Open flags (Linux asm-generic/fcntl.h)
#define O_RDONLY    00000000
#define O_WRONLY    00000001
#define O_RDWR      00000002
#define O_ACCMODE   00000003
#define O_CREAT     00000100
#define O_EXCL      00000200
#define O_TRUNC     00001000
#define O_APPEND    00002000
#define O_NONBLOCK  00004000
#define O_DIRECTORY 00200000
#define O_CLOEXEC   02000000

// poll events (Linux ABI)
#define POLLIN      0x0001
#define POLLOUT     0x0004
#define POLLERR     0x0008
#define POLLHUP     0x0010
#define POLLNVAL    0x0020

// TTY ioctl numbers (Linux ABI)
#define TCGETS      0x5401UL
#define TCSETS      0x5402UL
#define TCSETSW     0x5403UL
#define TCSETSF     0x5404UL
#define TCSBRK      0x5409UL
#define TCXONC      0x540AUL
#define TCFLSH      0x540BUL
#define TIOCSCTTY   0x540EUL
#define TIOCGSID    0x5429UL
#define TIOCGPGRP   0x540FUL
#define TIOCSPGRP   0x5410UL
#define TIOCGWINSZ  0x5413UL
#define TIOCSWINSZ  0x5414UL
#define FIONREAD    0x541BUL

// termios flags
#define TERMIOS_INLCR  0000100U
#define TERMIOS_IGNCR  0000200U
#define TERMIOS_ICRNL  0000400U
#define TERMIOS_OPOST  0000001U
#define TERMIOS_ONLCR  0000004U
#define TERMIOS_ISIG   0000001U
#define TERMIOS_ICANON 0000002U
#define TERMIOS_ECHO   0000010U
#define TERMIOS_ECHOE  0000020U
#define TERMIOS_ECHOK  0000040U
#define TERMIOS_ECHONL 0000100U
#define TERMIOS_NOFLSH 0000200U
#define TERMIOS_TOSTOP 0000400U
#define TERMIOS_ECHOCTL 0001000U
#define TERMIOS_IEXTEN 0100000U

struct linux_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[19];
};

struct linux_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

#define AT_FDCWD      (-100)
#define AT_REMOVEDIR  0x200
#define AT_EMPTY_PATH 0x1000

#define VFS_PATH_MAX  256

// lseek whence
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

// File mode bits (POSIX)
#define S_IFMT   0170000
#define S_IFIFO  0010000
#define S_IFCHR  0020000
#define S_IFDIR  0040000
#define S_IFREG  0100000
#define S_IFSOCK 0140000

// Linux RV64 (asm-generic/stat.h) 128-byte struct stat layout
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

enum vnode_type {
    VNODE_FILE = 1,
    VNODE_DIR,
    VNODE_CHARDEV,
    VNODE_PIPE,
    VNODE_SOCKET,
};

struct vnode;

// Linux getdents64 d_type constants
#define DT_UNKNOWN 0
#define DT_CHR     2
#define DT_DIR     4
#define DT_REG     8

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

struct vnode_ops {
    ssize_t (*read)(struct vnode *vn, size_t offset, void *buf, size_t len, int flags);
    ssize_t (*write)(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags);
    int (*truncate)(struct vnode *vn, size_t new_size);
    struct vnode *(*lookup)(struct vnode *dir, const char *name);
    struct vnode *(*create)(struct vnode *dir, const char *name, enum vnode_type type);
    int (*unlink)(struct vnode *dir, const char *name, bool is_dir);
    int (*rename)(struct vnode *old_dir, const char *old_name,
                  struct vnode *new_dir, const char *new_name);
    ssize_t (*getdents64)(struct vnode *dir, size_t *offset, void *buf, size_t len);
    void (*release)(struct vnode *vn);
};

struct vnode {
    enum vnode_type type;
    uint64_t ino;
    uint32_t mode;
    size_t size;
    const struct vnode_ops *ops;
    void *priv;
    int refcount;
};

struct file {
    struct vnode *vnode;
    size_t offset;
    int flags;
    int refcount;
};

void vfs_init(void);
int vfs_normalize_path(const char *cwd, const char *path, char *out, size_t out_size);
int vfs_mkdir(const char *path);
int vfs_unlink(const char *path, bool is_dir);
int vfs_rename(const char *old_path, const char *new_path);
int vfs_mount_vnode(const char *path, struct vnode *target);
int vfs_register_ro_file(const char *path, const void *data, size_t size);

struct file *vfs_open(const char *path, int flags, int *out_err);
struct file *vfs_file_from_vnode(struct vnode *vn, int flags);
int vfs_pipe(struct file **out_r, struct file **out_w);
void vfs_close(struct file *f);
struct file *vfs_dup(struct file *f);
ssize_t vfs_read(struct file *f, void *buf, size_t len);
ssize_t vfs_write(struct file *f, const void *buf, size_t len);
ssize_t vfs_pread(struct file *f, void *buf, size_t len, size_t offset);
ssize_t vfs_pwrite(struct file *f, const void *buf, size_t len, size_t offset);
int64_t vfs_lseek(struct file *f, int64_t offset, int whence);
int vfs_fstat(struct file *f, struct linux_stat *st);
int vfs_stat(const char *path, struct linux_stat *st);
int vfs_ftruncate(struct file *f, size_t new_size);
int vfs_truncate(const char *path, size_t new_size);
bool vfs_is_dir(const char *path);
ssize_t vfs_getdents64(struct file *f, void *buf, size_t len);
int vfs_read_file_all(const char *path, void **out_buf, size_t *out_size);
void vfs_free_file_buf(void *buf, size_t size);
short vfs_poll_events(struct file *f, short events);
