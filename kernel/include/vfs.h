// FILE: kernel/vfs.h
// Abstract Virtual File System (VFS), tmpfs, and character device interfaces

#pragma once

#include "common.h"
#include "cap.h"
#include "smp.h"

struct vfs_mutex {
    struct spinlock guard;
    volatile int locked;
    uint32_t reclaim_want; // A vnode's lock: pages reclaim asks the holder to free at unlock
    struct process *volatile owner; // Holder, only compared (for spinning while it runs)
};

void vfs_mutex_lock(struct vfs_mutex *m);
void vfs_mutex_unlock(struct vfs_mutex *m);
#include "arch_impl.h"

#define FICLONE     0x40049409UL // ioctl(dst, FICLONE, src_fd): share src's blocks (vFS)

struct vnode;
int vfs_ficlone(struct vnode *src, struct vnode *dst);

// Open flags (Linux asm-generic/fcntl.h)
#define O_RDONLY    00000000
#define O_WRONLY    00000001
#define O_RDWR      00000002
#define O_ACCMODE   00000003
#define O_CREAT     00000100
#define O_EXCL      00000200
#define O_NOCTTY    00000400
#define O_TRUNC     00001000
#define O_APPEND    00002000
#define O_NONBLOCK  00004000
#define O_DIRECTORY ARCH_O_DIRECTORY // These two differ between architectures
#define O_NOFOLLOW  ARCH_O_NOFOLLOW
#define O_PATH      010000000
#define O_CLOEXEC   02000000

// poll events (Linux ABI)
#define POLLIN      0x0001
#define POLLPRI     0x0002
#define POLLOUT     0x0004
#define POLLERR     0x0008
#define POLLHUP     0x0010
#define POLLNVAL    0x0020
#define POLLRDNORM  0x0040
#define POLLWRNORM  0x0100
#define POLLRDHUP   0x2000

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
#define TIOCOUTQ    0x5411UL
#define TIOCNOTTY   0x5422UL
#define TIOCGPTN    0x80045430UL
#define TIOCSPTLCK  0x40045431UL
#define TIOCGPTLCK  0x80045439UL
#define FIONREAD    0x541BUL
#define FIONBIO     0x5421UL
#define FIONCLEX    0x5450UL
#define FIOCLEX     0x5451UL

// termios flags
#define TERMIOS_ISTRIP 0000040U
#define TERMIOS_INLCR  0000100U
#define TERMIOS_IGNCR  0000200U
#define TERMIOS_ICRNL  0000400U
#define TERMIOS_IXON   0002000U
#define TERMIOS_IXANY  0004000U
#define TERMIOS_OPOST  0000001U
#define TERMIOS_ONLCR  0000004U
#define TERMIOS_OCRNL  0000010U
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
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR  0x200
#define AT_EACCESS    0x200
#define AT_SYMLINK_FOLLOW 0x400
#define AT_EMPTY_PATH 0x1000

#define VFS_PATH_MAX  4096
#define VFS_NAME_MAX  255
#define VFS_SYMLINK_MAX_DEPTH 40

// lseek whence
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

// File mode bits (POSIX)
#define S_IFMT   0170000
#define S_IFIFO  0010000
#define S_IFCHR  0020000
#define S_IFBLK  0060000
#define S_IFDIR  0040000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_IFSOCK 0140000
#define S_ISUID  0004000
#define S_ISGID  0002000
#define S_ISVTX  0001000

// access() modes
#define R_OK 4
#define W_OK 2
#define X_OK 1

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

struct linux_statfs {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t  f_fsid[2];
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
    uint64_t f_spare[4];
};

enum vnode_type {
    VNODE_FILE = 1,
    VNODE_DIR,
    VNODE_CHARDEV,
    VNODE_PIPE, // Anonymous pipe or named FIFO
    VNODE_SOCKET,
    VNODE_SYMLINK,
    VNODE_EVENT, // eventfd, timerfd, or signalfd
    VNODE_FD, // /dev/fd/N: opening it duplicates descriptor N
};

// st_dev values
#define DEV_DISK   1
#define DEV_TMPFS  2
#define DEV_DEVFS  3
#define DEV_PIPE   4
#define DEV_SOCKET 5
#define DEV_PROC   6
#define DEV_EVENT  7
#define DEV_PTS    8

struct vnode;

// Linux getdents64 d_type constants
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_REG     8
#define DT_LNK     10

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

// File system operations. All of them run with the VFS mutex held, except `read` and `write` of
// pipes, sockets, and devices. The VFS layer performs permission and type checks, and keeps
// link counts, timestamps, and directory parents up to date.
struct vnode_ops {
    // Devices only: called for each open file and its last close, without the VFS mutex.
    // open() may replace the vnode, dropping its reference.
    int (*open)(struct vnode **vn, int flags);
    void (*close)(struct vnode *vn);
    // Called after closing a reference to an open file of this kind when others remain, if
    // unref_wanted() (asked before the reference goes) is missing or says so.
    void (*unref)(void);
    bool (*unref_wanted)(struct vnode *vn);
    // Pipes, sockets, devices, and other files that are not plain data. Both run without the VFS
    // mutex. Without poll() a file is always ready; without ioctl() requests fail with -ENOTTY.
    // Whatever makes a file ready calls proc_wakeup_io().
    short (*poll)(struct vnode *vn, int flags, short events);
    int (*ioctl)(struct vnode *vn, unsigned long req, vaddr_t arg_va);
    ssize_t (*read)(struct vnode *vn, size_t offset, void *buf, size_t len, int flags);
    ssize_t (*write)(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags);
    int (*truncate)(struct vnode *vn, size_t new_size);
    // Directories. lookup() returns a borrowed reference that is valid while the entry exists.
    struct vnode *(*lookup)(struct vnode *dir, const char *name);
    struct vnode *(*alloc)(struct vnode *dir, uint32_t mode); // New unlinked inode, one reference
    int (*add)(struct vnode *dir, const char *name, struct vnode *vn);
    int (*remove)(struct vnode *dir, const char *name);
    int (*replace)(struct vnode *dir, const char *name, struct vnode *vn); // Existing entry
    bool (*is_empty)(struct vnode *dir);
    bool (*name_of)(struct vnode *dir, const struct vnode *child, char name[VFS_NAME_MAX + 1]);
    ssize_t (*getdents64)(struct vnode *dir, size_t *offset, void *buf, size_t len);
    void (*sync)(struct vnode *vn); // Persist metadata
    // Page of file data that mappings share with the file system itself, with a new reference.
    // File systems without this operation get a page cache.
    int (*get_page)(struct vnode *vn, size_t index, paddr_t *out);
    void (*statfs)(struct vnode *vn, struct linux_statfs *st);
    void (*release)(struct vnode *vn); // Last reference dropped
};

struct pipe_buf;
struct page_cache;
struct file_lock;

struct vnode {
    struct vfs_mutex lock;
    enum vnode_type type;
    uint32_t dev;
    uint32_t fsid;            // Instance of a file system kind that has several (tmpfs); 0: one
    uint64_t ino;
    uint32_t mode; // Type and permission bits
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t rdev;
    size_t size;
    uint64_t atime; // Nanoseconds since the epoch
    uint64_t mtime;
    uint64_t ctime;
    const struct vnode_ops *ops;
    void *priv;
    // One reference is held by the file system while nlink > 0, one per user otherwise.
    int refcount;
    struct vnode *parent;  // Directories only; NULL once removed
    struct vnode *mounted; // Root of the file system mounted on this directory
    struct vnode *covers;  // For such a root: the directory it is mounted on
    struct pipe_buf *pipe; // Pipes and FIFOs that are open
    struct file_lock *locks;
    struct page_cache *cache; // Pages of mapped files
    int running;              // Program mappings; the file may not be modified meanwhile
    int shared_writers;       // Shared mappings that may write, which F_SEAL_WRITE refuses
    uint32_t seals;           // F_SEAL_* of a memfd; VNODE_SEALABLE once it may take seals
    char *path;               // Absolute path a regular file was first opened by, for /proc/PID/maps
};

struct epitem;

struct file {
    struct vnode *vnode;
    size_t offset;
    int flags;
    int refcount;
    uint64_t rights;
    struct epitem *epitems; // epoll items watching this file (protected by the epoll lock)
};

struct vattr {
    bool set_mode, set_uid, set_gid, set_atime, set_mtime;
    uint32_t mode, uid, gid;
    uint64_t atime, mtime;
};

void vfs_init(void);
int vfs_mount(const char *path, struct vnode *fs_root); // NULL path mounts the root
// mount(2) and umount2(2) for root; `source` and `fstype` come from user space
int vfs_mount_fs(const char *source, const char *target, const char *fstype, unsigned long flags,
                 const char *data);
int vfs_umount(const char *target, int flags);
ssize_t vfs_show_mounts(char *buf, size_t size); // /proc/mounts
ssize_t vfs_show_mounts_locked(char *buf, size_t size); // /proc/mounts
int vfs_chroot(struct vnode *dir); // Consumes the reference
void vnode_init(struct vnode *vn, uint32_t mode);
struct vnode *vnode_get(struct vnode *vn);
void vnode_put(struct vnode *vn);
void vnode_put_locked(struct vnode *vn); // From file system operations
void vfs_lookup_barrier(void);           // Wait for the path walks running now
uint64_t realtime_ns(void);

// Path operations. `at` is the directory relative paths start from (NULL: current directory).
int vfs_openat(struct vnode *at, const char *path, int flags, uint32_t mode, struct file **out);
int vfs_lookupat(struct vnode *at, const char *path, bool follow, struct vnode **out); // Referenced
int vfs_mkdirat(struct vnode *at, const char *path, uint32_t mode);
int vfs_mknodat(struct vnode *at, const char *path, uint32_t mode, uint64_t dev);
// Create a socket node for bind(). Returns it with a reference.
int vfs_mksock(const char *path, struct vnode **out);
int vfs_symlinkat(const char *target, struct vnode *at, const char *path);
int vfs_linkat(struct vnode *old_at, const char *old_path, struct vnode *new_at,
               const char *new_path, bool follow);
int vfs_unlinkat(struct vnode *at, const char *path, bool is_dir);
int vfs_renameat(struct vnode *old_at, const char *old_path, struct vnode *new_at,
                 const char *new_path, bool no_replace);
int vfs_getcwd(char *buf, size_t size);
// Absolute path of a directory, for file system operations. Returns its size or an error.
int vfs_dir_path(struct vnode *dir, char *buf, size_t size);
int vfs_dir_path_locked(struct vnode *dir, char *buf, size_t size);
void vfs_dcache_stats(uint64_t *hits, uint64_t *misses, uint64_t *entries, uint64_t *invalidations);
// Open a program for execution, checking permission, and read its first `*header_len` bytes (up
// to a page). The caller drops the vnode and frees `*out_path`, its absolute path.
int vfs_open_program(const char *path, uint8_t *header, size_t *header_len, struct vnode **out_vn,
                     char **out_path);

// Vnode operations
ssize_t vfs_readlink(struct vnode *vn, char *buf, size_t len);
void vfs_stat(struct vnode *vn, struct linux_stat *st);
void vfs_statfs(struct vnode *vn, struct linux_statfs *st);
int vfs_setattr(struct vnode *vn, const struct vattr *attr, bool times_now);
int vfs_access(struct vnode *vn, int mode, bool effective_ids);
int vfs_truncate(struct vnode *vn, size_t new_size);

// Pages of mapped files. vfs_get_pages() returns referenced pages, or 0 for those beyond the end
// of the file, and fails only if not even the first could be read.
int vfs_get_pages(struct vnode *vn, size_t index, size_t count, paddr_t *out);
void vfs_mark_page_dirty(struct vnode *vn, size_t index);
void vfs_note_mapped_read(struct vnode *vn);
void vfs_sync_pages(struct vnode *vn);
int vfs_fsync(struct vnode *vn);
void vfs_sync_all(void);
size_t vfs_shrink_page_cache(size_t target); // Free up to `target` unused pages; returns how many
size_t vfs_page_cache_reclaimable(void);      // Cached pages that are clean and not mapped
size_t vfs_page_cache_size(void);
bool vfs_cache_page_clean_locked(const struct vnode *vn, size_t index, paddr_t pa); // vn->lock held

// Open files
struct file *vfs_file_from_vnode(struct vnode *vn, int flags); // Consumes the vnode reference
bool vfs_seekable_device(const struct vnode *vn);
void vfs_close(struct file *f);
struct file *vfs_dup(struct file *f);
struct file *vfs_tryget(struct file *f); // A new reference, or NULL if the last one is gone
ssize_t vfs_read(struct file *f, void *buf, size_t len);
ssize_t vfs_write(struct file *f, const void *buf, size_t len);
int vfs_fsize_limit(size_t offset, size_t *len); // RLIMIT_FSIZE: shortens *len, or -EFBIG and SIGXFSZ
ssize_t vfs_pread(struct file *f, void *buf, size_t len, size_t offset);
ssize_t vfs_pwrite(struct file *f, const void *buf, size_t len, size_t offset);
int64_t vfs_lseek(struct file *f, int64_t offset, int whence);
ssize_t vfs_getdents64(struct file *f, void *buf, size_t len);
short vfs_poll_events(struct file *f, short events);
// Append one directory entry to a getdents64 buffer. Returns false if it does not fit.
bool vfs_emit_dirent(void *buf, size_t len, size_t *used, uint64_t ino, int64_t next_offset,
                     uint32_t mode, const char *name, size_t name_len);

// kernel/fs/tmpfs.c, devfs.c, procfs.c
struct vnode *tmpfs_create_root(uint32_t mode);
struct vnode *tmpfs_create_anonymous(size_t size); // Unnamed file behind shared memory
size_t tmpfs_used_pages(void);

// Seals of memfd_create() files (fcntl F_ADD_SEALS, F_GET_SEALS)
#define F_SEAL_SEAL         0x0001U
#define F_SEAL_SHRINK       0x0002U
#define F_SEAL_GROW         0x0004U
#define F_SEAL_WRITE        0x0008U
#define F_SEAL_FUTURE_WRITE 0x0010U
#define F_SEAL_ALL          0x001fU
#define VNODE_SEALABLE      0x80000000U // In vnode.seals: a memfd, whose seals fcntl may change
#define DEV_ZERO_RDEV (1UL << 8 | 5UL)
struct vnode *devfs_create_root(void);
struct vnode *procfs_create_root(void);
void tmpfs_destroy(struct vnode *root); // Free an unmounted tmpfs
bool tmpfs_busy(struct vnode *root);    // Something besides the tree refers to a node of it
struct vnode *devfs_find(uint32_t type, uint64_t rdev); // Referenced device vnode, or NULL

// inotify (kernel/fs/inotify.c)
#define IN_ACCESS        0x00000001
#define IN_MODIFY        0x00000002
#define IN_ATTRIB        0x00000004
#define IN_CLOSE_WRITE   0x00000008
#define IN_CLOSE_NOWRITE 0x00000010
#define IN_OPEN          0x00000020
#define IN_MOVED_FROM    0x00000040
#define IN_MOVED_TO      0x00000080
#define IN_CREATE        0x00000100
#define IN_DELETE        0x00000200
#define IN_DELETE_SELF   0x00000400
#define IN_MOVE_SELF     0x00000800
#define IN_UNMOUNT       0x00002000
#define IN_ISDIR         0x40000000
void inotify_event(struct vnode *vn, uint32_t mask, uint32_t cookie, const char *name);
void inotify_vnode_gone(struct vnode *vn);
uint32_t inotify_cookie(void);
long inotify_init1(int flags);
long inotify_add_watch(struct file *f, struct vnode *target, uint32_t mask);
long inotify_rm_watch(struct file *f, int wd);

// POSIX message queues (kernel/fs/mqueue.c); names come without the leading slash
long mq_open_kernel(const char *name, int flags, uint32_t mode, vaddr_t attr_va);
long mq_unlink_kernel(const char *name);
long mq_timedsend_kernel(int fd, vaddr_t buf_va, size_t len, unsigned prio, vaddr_t ts_va);
long mq_timedreceive_kernel(int fd, vaddr_t buf_va, size_t len, vaddr_t prio_va, vaddr_t ts_va);
long mq_notify_kernel(int fd, vaddr_t sev_va);
long mq_getsetattr_kernel(int fd, vaddr_t new_va, vaddr_t old_va);
bool procfs_is_mem(const struct vnode *vn); // /proc/PID/mem, whose I/O must not hold fs_mutex

// kernel/fs/pipe.c
extern const struct vnode_ops pipe_ops;
int vfs_pipe(struct file **out_r, struct file **out_w);
short pipe_poll(struct vnode *vn, int flags, short events);
int pipe_open_fifo(struct vnode *vn, int flags); // May block for a peer
void pipe_close_end(struct vnode *vn, int flags);
ssize_t pipe_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags);
ssize_t pipe_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags);

// kernel/fs/lock.c: advisory locks
struct linux_flock {
    int16_t l_type;
    int16_t l_whence;
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
    int32_t pad;
};
#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2
long lock_fcntl(struct file *f, struct linux_flock *fl, bool ofd, bool get, bool wait);
long lock_flock(struct file *f, int op);
void lock_release_process(struct vnode *vn, const void *group); // Any close() by the process
void lock_release_file(struct vnode *vn, const struct file *f); // Last close of an open file
