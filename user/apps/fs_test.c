// FILE: user/apps/fs_test.c
// Regression tests for the VFS and vFS v3. Usage: fs_test [case | persist-write | persist-check]

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("  %s:%d: %s (errno=%d)\n", __func__, __LINE__, #cond, errno);      \
            return 1;                                                                  \
        }                                                                              \
    } while (0)
#define FAILS(expr, err) CHECK((errno = 0, (expr)) == -1 && errno == (err))

static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    ssize_t n = write(fd, text, strlen(text));
    close(fd);
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

static int has(const char *path, const char *text)
{
    char buf[256] = {0};
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n == (ssize_t)strlen(text) && memcmp(buf, text, strlen(text)) == 0;
}

static struct stat st_of(const char *path)
{
    struct stat st;
    memset(&st, 0, sizeof(st));
    lstat(path, &st);
    return st;
}

static int child_ok(pid_t pid)
{
    int st = -1;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// Each test runs in a fresh directory, on both file systems.
static int t_links(void)
{
    CHECK(put("a", "one") == 0);
    CHECK(link("a", "b") == 0 && st_of("a").st_nlink == 2 && st_of("a").st_ino == st_of("b").st_ino);
    FAILS(link("a", "b"), EEXIST);
    CHECK(unlink("a") == 0 && has("b", "one") && st_of("b").st_nlink == 1);
    CHECK(mkdir("d", 0755) == 0 && st_of("d").st_nlink == 2);
    FAILS(link("d", "d2"), EPERM);
    CHECK(mkdir("d/e", 0755) == 0 && st_of("d").st_nlink == 3);

    CHECK(symlink("../b", "d/rel") == 0 && has("d/rel", "one"));
    char buf[32] = {0};
    CHECK(readlink("d/rel", buf, sizeof(buf)) == 4 && strcmp(buf, "../b") == 0);
    CHECK(S_ISLNK(st_of("d/rel").st_mode) && st_of("d/rel").st_size == 4);
    FAILS(readlink("b", buf, sizeof(buf)), EINVAL);
    CHECK(symlink("d/e", "de") == 0 && put("de/f", "x") == 0 && has("d/e/f", "x"));
    // ".." is relative to the directory a symlink points to, not to the link.
    CHECK(has("de/../rel", "one"));
    CHECK(symlink("loop2", "loop1") == 0 && symlink("loop1", "loop2") == 0);
    FAILS(open("loop1", O_RDONLY), ELOOP);
    FAILS(open("d/rel", O_RDONLY | O_NOFOLLOW), ELOOP);
    CHECK(symlink("made", "dangling") == 0);
    FAILS(open("dangling", O_WRONLY | O_CREAT | O_EXCL, 0644), EEXIST);
    CHECK(put("dangling", "via link") == 0 && has("made", "via link"));
    CHECK(unlink("dangling") == 0 && has("made", "via link"));
    return 0;
}

static int t_unlinked(void)
{
    // A deleted file stays usable until its last descriptor closes, and its blocks are not reused.
    int fd = open("gone", O_RDWR | O_CREAT, 0600);
    char block[4096], other[4096], back[4096];
    memset(block, 'G', sizeof(block));
    memset(other, 'o', sizeof(other));
    CHECK(fd >= 0 && write(fd, block, sizeof(block)) == sizeof(block) && unlink("gone") == 0);
    int fd2 = open("other", O_RDWR | O_CREAT, 0600);
    for (int i = 0; i < 20; i++) CHECK(write(fd2, other, sizeof(other)) == sizeof(other));
    CHECK(pread(fd, back, sizeof(back), 0) == sizeof(back) && memcmp(back, block, sizeof(back)) == 0);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_nlink == 0);
    CHECK(close(fd) == 0 && close(fd2) == 0);
    // Space comes back once it closes.
    struct statvfs v0, v1;
    CHECK(statvfs(".", &v0) == 0);
    fd = open("big", O_RDWR | O_CREAT, 0600);
    for (int i = 0; i < 600; i++) CHECK(write(fd, block, sizeof(block)) == sizeof(block));
    CHECK(statvfs(".", &v1) == 0 && v0.f_bfree - v1.f_bfree >= 600);
    CHECK(unlink("big") == 0 && close(fd) == 0);
    CHECK(statvfs(".", &v1) == 0 && v1.f_bfree == v0.f_bfree);
    // A removed working directory.
    CHECK(mkdir("cwd", 0755) == 0 && chdir("cwd") == 0 && rmdir("../cwd") == 0);
    char path[64];
    CHECK(getcwd(path, sizeof(path)) == NULL && errno == ENOENT);
    FAILS(open("new", O_CREAT | O_WRONLY, 0644), ENOENT);
    return 0;
}

static int t_rename(void)
{
    CHECK(put("a", "A") == 0 && put("b", "B") == 0);
    CHECK(rename("a", "b") == 0 && has("b", "A") && access("a", F_OK) == -1);
    CHECK(mkdir("d1", 0755) == 0 && mkdir("d1/sub", 0755) == 0 && mkdir("d2", 0755) == 0);
    FAILS(rename("d1", "d1/sub/x"), EINVAL);
    FAILS(rename("b", "d1"), EISDIR);
    FAILS(rename("d1", "b"), ENOTDIR);
    FAILS(rename("d2", "d1"), ENOTEMPTY);
    CHECK(rename("d1/sub", "d2/sub") == 0 && st_of("d1").st_nlink == 2 && st_of("d2").st_nlink == 3);
    CHECK(chdir("d2/sub") == 0);
    char path[128];
    CHECK(getcwd(path, sizeof(path)) != NULL && strstr(path, "/d2/sub") != NULL);
    CHECK(put("../../via-parent", "ok") == 0 && chdir("../..") == 0 && has("via-parent", "ok"));
    CHECK(rename("d2", "d1") == 0 && access("d1/sub", F_OK) == 0); // Replaces an empty directory
    FAILS(rmdir("d1"), ENOTEMPTY);
    FAILS(unlink("d1"), EISDIR);
    FAILS(rmdir("b"), ENOTDIR);
    FAILS(rmdir("d1/."), EINVAL);
    FAILS(open("b/", O_RDONLY), ENOTDIR);
    return 0;
}

static int t_times(void)
{
    time_t t0 = time(NULL);
    CHECK(put("f", "x") == 0);
    struct stat st = st_of("f");
    CHECK(st.st_mtime >= t0 && st.st_mtime <= t0 + 5 && st.st_ctime >= t0);
    struct timespec ts[2] = {{1000, 5}, {2000, 7}};
    CHECK(utimensat(AT_FDCWD, "f", ts, 0) == 0);
    st = st_of("f");
    CHECK(st.st_atim.tv_sec == 1000 && st.st_mtim.tv_sec == 2000 && st.st_mtim.tv_nsec == 7 && st.st_ctime >= t0);
    ts[0].tv_nsec = UTIME_OMIT;
    ts[1].tv_nsec = UTIME_NOW;
    CHECK(utimensat(AT_FDCWD, "f", ts, 0) == 0);
    st = st_of("f");
    CHECK(st.st_atim.tv_sec == 1000 && st.st_mtime >= t0);
    CHECK(utimensat(AT_FDCWD, ".", (struct timespec[2]){{5, 0}, {5, 0}}, 0) == 0);
    CHECK(put("g", "") == 0 && st_of(".").st_mtime >= t0); // Creating an entry touches the directory
    return 0;
}

static int t_perms(void)
{
    mode_t old = umask(027);
    int fd = open("m", O_CREAT | O_WRONLY, 0666);
    CHECK(fd >= 0 && close(fd) == 0 && (st_of("m").st_mode & 07777) == 0640);
    CHECK(mkdir("md", 0777) == 0 && (st_of("md").st_mode & 07777) == 0750);
    umask(old);
    CHECK(chmod("m", 04711) == 0 && (st_of("m").st_mode & 07777) == 04711);
    CHECK(put("secret", "s") == 0 && chmod("secret", 0600) == 0);
    CHECK(put("mine", "m") == 0 && chown("mine", 1000, 1000) == 0 && chmod("mine", 0640) == 0);
    CHECK(put("team", "t") == 0 && chown("team", 0, 50) == 0 && chmod("team", 0040) == 0);
    CHECK(mkdir("closed", 0700) == 0 && put("closed/in", "i") == 0);
    CHECK(mkdir("sticky", 0755) == 0 && chmod("sticky", 01777) == 0 && put("sticky/root", "r") == 0);
    CHECK(chmod(".", 0755) == 0);
    FAILS(execl("./secret", "secret", NULL), EACCES);
    pid_t pid = fork();
    if (pid == 0) {
        gid_t groups[] = {50};
        if (setgroups(1, groups) || setgid(1000) || setuid(1000)) _exit(1);
        if (setuid(0) != -1 || errno != EPERM) _exit(2);
        if (open("secret", O_RDONLY) != -1 || errno != EACCES) _exit(3);
        if (!has("mine", "m") || !has("team", "t")) _exit(4);
        if (open("team", O_WRONLY) != -1 || errno != EACCES) _exit(5);
        if (open("closed/in", O_RDONLY) != -1 || errno != EACCES) _exit(6);
        if (open("new", O_CREAT | O_WRONLY, 0644) != -1 || errno != EACCES) _exit(7);
        if (unlink("sticky/root") != -1 || errno != EPERM) _exit(8);
        if (put("sticky/own", "o") != 0 || st_of("sticky/own").st_uid != 1000 || unlink("sticky/own")) _exit(9);
        if (chmod("secret", 0666) != -1 || errno != EPERM) _exit(10);
        if (chown("mine", 0, 0) != -1 || errno != EPERM) _exit(11);
        if (kill(getppid(), 0) != -1 || errno != EPERM) _exit(12);
        if (access("mine", R_OK | W_OK) != 0 || access("mine", X_OK) != -1) _exit(13);
        _exit(0);
    }
    int st = -1;
    CHECK(waitpid(pid, &st, 0) == pid);
    if (st != 0) printf("  unprivileged step %d failed\n", WEXITSTATUS(st));
    CHECK(st == 0);
    return 0;
}

static int t_at(void)
{
    CHECK(mkdir("dir", 0755) == 0 && put("dir/f", "in dir") == 0 && put("f", "outside") == 0);
    int d = open("dir", O_RDONLY | O_DIRECTORY);
    CHECK(d >= 0);
    char buf[16] = {0};
    int fd = openat(d, "f", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buf, sizeof(buf)) == 6 && strcmp(buf, "in dir") == 0 && close(fd) == 0);
    struct stat st;
    CHECK(fstatat(d, "f", &st, 0) == 0 && st.st_size == 6);
    CHECK(mkdirat(d, "sub", 0755) == 0 && symlinkat("f", d, "l") == 0 && linkat(d, "f", d, "h", 0) == 0);
    CHECK(renameat(d, "h", AT_FDCWD, "moved") == 0 && has("moved", "in dir"));
    CHECK(unlinkat(d, "sub", AT_REMOVEDIR) == 0 && unlinkat(d, "l", 0) == 0);
    FAILS(openat(99, "f", O_RDONLY), EBADF);
    int file = open("f", O_RDONLY);
    FAILS(openat(file, "f", O_RDONLY), ENOTDIR);
    CHECK(fchdir(d) == 0 && has("f", "in dir") && chdir("..") == 0);
    close(file);
    // Reading a directory while deleting from it must not skip entries.
    char name[300];
    for (int i = 0; i < 200; i++) {
        snprintf(name, sizeof(name), "dir/entry-%03d", i);
        CHECK(put(name, "") == 0);
    }
    DIR *dp = opendir("dir");
    struct dirent *de;
    int seen = 0;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        CHECK(de->d_type == DT_REG && unlinkat(dirfd(dp), de->d_name, 0) == 0);
        seen++;
    }
    closedir(dp);
    CHECK(seen == 201 && rmdir("dir") == 0);
    // Long names.
    memset(name, 'n', sizeof(name));
    name[255] = '\0';
    CHECK(put(name, "long") == 0 && has(name, "long"));
    name[255] = 'n';
    name[256] = '\0';
    FAILS(open(name, O_CREAT | O_WRONLY, 0644), ENAMETOOLONG);
    close(d);
    return 0;
}

static int t_data(void)
{
    // Sparse writes past the direct and indirect ranges, then shrink and regrow.
    int fd = open("sparse", O_RDWR | O_CREAT, 0644);
    const off_t far = 4096L * (12 + 1024 + 3000) + 123;
    char buf[8] = {0};
    CHECK(fd >= 0 && pwrite(fd, "end", 3, far) == 3 && pwrite(fd, "mid", 3, 4096 * 500) == 3);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == far + 3);
    CHECK(pread(fd, buf, 3, far) == 3 && memcmp(buf, "end", 3) == 0);
    CHECK(pread(fd, buf, 3, 4096 * 100) == 3 && memcmp(buf, "\0\0\0", 3) == 0);
    CHECK(ftruncate(fd, 4096 * 500 + 1) == 0 && ftruncate(fd, far) == 0);
    CHECK(pread(fd, buf, 3, 4096 * 500) == 3 && memcmp(buf, "m\0\0", 3) == 0);
    CHECK(pread(fd, buf, 3, far - 3) == 3 && memcmp(buf, "\0\0\0", 3) == 0);
    CHECK(lseek(fd, 0, SEEK_END) == far);
    FAILS(lseek(fd, -1, SEEK_SET), EINVAL);
    close(fd);
    // O_APPEND from several processes never overwrites.
    for (int i = 0; i < 4; i++) {
        if (fork() == 0) {
            int a = open("log", O_WRONLY | O_CREAT | O_APPEND, 0644);
            for (int k = 0; k < 50; k++) if (write(a, "0123456789", 10) != 10) _exit(1);
            _exit(0);
        }
    }
    int s;
    while (wait(&s) > 0) CHECK(s == 0);
    CHECK(st_of("log").st_size == 2000);
    return 0;
}

static int t_fifo(void)
{
    CHECK(mkfifo("ff", 0600) == 0 && S_ISFIFO(st_of("ff").st_mode));
    FAILS(open("ff", O_WRONLY | O_NONBLOCK), ENXIO);
    pid_t pid = fork();
    if (pid == 0) {
        int w = open("ff", O_WRONLY); // Blocks until the reader arrives
        _exit(write(w, "through", 7) == 7 ? 0 : 1);
    }
    usleep(30000);
    char buf[16] = {0};
    int r = open("ff", O_RDONLY);
    CHECK(r >= 0 && read(r, buf, sizeof(buf)) == 7 && strcmp(buf, "through") == 0);
    CHECK(child_ok(pid) && read(r, buf, sizeof(buf)) == 0);
    close(r);
    r = open("ff", O_RDONLY | O_NONBLOCK);
    struct pollfd pf = {.fd = r, .events = POLLIN};
    CHECK(r >= 0 && poll(&pf, 1, 0) == 0); // No writer yet
    close(r);
    return 0;
}

static int t_locks(void)
{
    int fd = open("lk", O_RDWR | O_CREAT, 0644);
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 100};
    CHECK(fcntl(fd, F_SETLK, &fl) == 0);
    fl = (struct flock){.l_type = F_UNLCK, .l_whence = SEEK_SET, .l_start = 40, .l_len = 20};
    CHECK(fcntl(fd, F_SETLK, &fl) == 0); // Splits the lock
    pid_t pid = fork();
    if (pid == 0) {
        struct flock q = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
        if (fcntl(fd, F_GETLK, &q) != 0 || q.l_type != F_WRLCK || q.l_pid != getppid()) _exit(1);
        q = (struct flock){.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 45, .l_len = 10};
        if (fcntl(fd, F_SETLK, &q) != 0) _exit(2);
        q.l_start = 60;
        if (fcntl(fd, F_SETLK, &q) != -1 || errno != EAGAIN) _exit(3);
        _exit(fcntl(fd, F_SETLKW, &q) == 0 ? 0 : 4); // Waits for the parent to close
    }
    usleep(50000);
    int tmp = open("lk", O_RDONLY);
    close(tmp); // POSIX: closing any descriptor for the file drops the process's locks
    CHECK(child_ok(pid));

    CHECK(flock(fd, LOCK_EX) == 0);
    int fd2 = open("lk", O_RDWR);
    FAILS(flock(fd2, LOCK_SH | LOCK_NB), EAGAIN);
    close(fd);
    CHECK(flock(fd2, LOCK_SH | LOCK_NB) == 0);
    close(fd2);
    return 0;
}

static void *late_close(void *arg)
{
    usleep(30000);
    close(*(int *)arg);
    return NULL;
}

static int t_fds(void)
{
    // /dev/fd names the caller's descriptors, as used by process substitution.
    int p[2];
    CHECK(pipe(p) == 0 && write(p[1], "sub", 3) == 3);
    char path[32], buf[64] = {0};
    snprintf(path, sizeof(path), "/dev/fd/%d", p[0]);
    int fd = open(path, O_RDONLY);
    struct stat st;
    CHECK(fd >= 0 && read(fd, buf, sizeof(buf)) == 3 && strcmp(buf, "sub") == 0);
    CHECK(stat(path, &st) == 0 && S_ISFIFO(st.st_mode));
    FAILS(open(path, O_WRONLY), EACCES);
    close(fd);
    // Closing a descriptor another thread is blocked on must not free it under that thread.
    pthread_t t;
    CHECK(pthread_create(&t, NULL, late_close, &p[0]) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        usleep(80000);
        _exit(write(p[1], "late", 4) == 4 ? 0 : 1);
    }
    CHECK(read(p[0], buf, sizeof(buf)) == 4);
    pthread_join(t, NULL);
    CHECK(child_ok(pid));
    FAILS(close(p[0]), EBADF);
    close(p[1]);
    FAILS(open("/dev/fd/99", O_RDONLY), ENOENT);
    unsigned char r1[32], r2[32];
    fd = open("/dev/urandom", O_RDONLY);
    CHECK(read(fd, r1, 32) == 32 && read(fd, r2, 32) == 32 && memcmp(r1, r2, 32) != 0 && close(fd) == 0);
    fd = open("/dev/full", O_WRONLY);
    FAILS(write(fd, "x", 1), ENOSPC);
    close(fd);
    return 0;
}

static int t_exec(void)
{
    CHECK(put("s", "#!/bin/bash\necho \"got:$0:$1:$#\"\n") == 0);
    FAILS(execl("./s", "s", NULL), EACCES); // Not executable yet
    CHECK(chmod("s", 0755) == 0);
    // Arguments longer and more numerous than the old fixed limits.
    static char big[60000];
    memset(big, 'v', sizeof(big) - 1);
    char *argv[402] = {"s", "first"};
    for (int i = 2; i < 401; i++) argv[i] = "x";
    argv[400] = big;
    int p[2];
    CHECK(pipe(p) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        execv("./s", argv);
        _exit(1);
    }
    close(p[1]);
    char buf[64] = {0};
    CHECK(read(p[0], buf, sizeof(buf) - 1) > 0 && strcmp(buf, "got:./s:first:400\n") == 0);
    close(p[0]);
    CHECK(child_ok(pid));
    static char huge[140000];
    memset(huge, 'v', sizeof(huge) - 1);
    FAILS(execl("/usr/vos/bin/calc", "calc", huge, NULL), E2BIG);
    return 0;
}

// Many processes creating, renaming, linking, and deleting in shared directories.
static int t_stress(void)
{
    enum { PROCS = 6, ROUNDS = 150 };
    CHECK(mkdir("x", 0755) == 0 && mkdir("y", 0755) == 0);
    for (int p = 0; p < PROCS; p++) {
        if (fork() == 0) {
            unsigned seed = (unsigned)p * 7919 + 1;
            char a[64], b[64], text[600];
            memset(text, 'a' + p, sizeof(text) - 1);
            text[sizeof(text) - 1] = '\0';
            for (int i = 0; i < ROUNDS; i++) {
                snprintf(a, sizeof(a), "%c/f%d", rand_r(&seed) % 2 ? 'x' : 'y', rand_r(&seed) % 12);
                snprintf(b, sizeof(b), "%c/f%d", rand_r(&seed) % 2 ? 'x' : 'y', rand_r(&seed) % 12);
                switch (rand_r(&seed) % 6) {
                case 0: case 1: (void)put(a, text); break;
                case 2: (void)rename(a, b); break;
                case 3: (void)link(a, b); break;
                case 4: (void)unlink(a); break;
                default: {
                    snprintf(a, sizeof(a), "x/own%d-%d", p, i);
                    snprintf(b, sizeof(b), "y/own%d-%d", p, i);
                    if (mkdir(a, 0755) || rename(a, b) || access(b, F_OK) || rmdir(b)) _exit(1);
                }
                }
            }
            _exit(0);
        }
    }
    int st;
    while (wait(&st) > 0) CHECK(st == 0);
    return 0;
}

static const struct { const char *name; int (*fn)(void); } tests[] = {
    {"links", t_links}, {"unlinked", t_unlinked}, {"rename", t_rename}, {"times", t_times},
    {"perms", t_perms}, {"at", t_at}, {"data", t_data}, {"fifo", t_fifo}, {"locks", t_locks},
    {"fds", t_fds}, {"exec", t_exec}, {"stress", t_stress},
};

static int persist_write(void)
{
    mkdir("/home/v3", 0750);
    CHECK(put("/home/v3/file", "kept") == 0 && link("/home/v3/file", "/home/v3/hard") == 0);
    CHECK(symlink("file", "/home/v3/soft") == 0 && mkfifo("/home/v3/fifo", 0600) == 0);
    struct timespec ts[2] = {{111, 0}, {222, 333}};
    CHECK(chown("/home/v3/file", 7, 8) == 0 && chmod("/home/v3/file", 0604) == 0);
    CHECK(utimensat(AT_FDCWD, "/home/v3/file", ts, 0) == 0);
    puts("[TEST] fs persist-write: PASS");
    return 0;
}

static int persist_check(void)
{
    struct stat st = st_of("/home/v3/hard");
    CHECK(st.st_nlink == 2 && st.st_uid == 7 && st.st_gid == 8 && (st.st_mode & 07777) == 0604);
    CHECK(st.st_mtim.tv_sec == 222 && st.st_mtim.tv_nsec == 333);
    CHECK(has("/home/v3/soft", "kept") && S_ISFIFO(st_of("/home/v3/fifo").st_mode));
    CHECK((st_of("/home/v3").st_mode & 07777) == 0750);
    puts("[TEST] fs persist-check: PASS");
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "persist-write") == 0) return persist_write();
    if (argc > 1 && strcmp(argv[1], "persist-check") == 0) return persist_check();
    static const char *const roots[] = {"/tmp", "/home"};
    int failed = 0, ran = 0;
    for (size_t r = 0; r < 2; r++) {
        for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
            if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
            char dir[64];
            snprintf(dir, sizeof(dir), "%s/t-%s", roots[r], tests[i].name);
            fflush(stdout);
            pid_t pid = fork(); // Contain changes to the working directory and signals
            if (pid == 0) {
                if (mkdir(dir, 0755) != 0 || chdir(dir) != 0) {
                    printf("  cannot use %s (errno=%d)\n", dir, errno);
                    _exit(1);
                }
                exit(tests[i].fn());
            }
            int ok = child_ok(pid);
            printf("  %-5s %-9s %s\n", roots[r], tests[i].name, ok ? "ok" : "FAIL");
            failed += !ok;
            ran++;
        }
    }
    printf("[TEST] fs_test: %s (%d/%d)\n", failed ? "FAIL" : "PASS", ran - failed, ran);
    return failed != 0;
}
