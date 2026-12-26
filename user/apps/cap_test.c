// FILE: user/apps/cap_test.c
// Smoke test for Phase 24 step 8: Capsicum-style capability file descriptors.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "vos_cap.h"

#define CHECK(expr) do {                                                        \
    if (!(expr)) {                                                              \
        fprintf(stderr, "cap_test: FAIL line %d: %s (errno=%d)\n",              \
                __LINE__, #expr, errno);                                        \
        return 1;                                                               \
    }                                                                           \
} while (0)

#define CHECK_ERR(call, want) do {                                              \
    errno = 0;                                                                  \
    long r_ = (long)(call);                                                     \
    if (r_ != -1 || errno != (want)) {                                          \
        fprintf(stderr, "cap_test: FAIL line %d: %s returned %ld errno=%d (want %d)\n", \
                __LINE__, #call, r_, errno, (want));                            \
        return 1;                                                               \
    }                                                                           \
} while (0)

static int run_in_child(int (*fn)(void *), void *arg)
{
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        _exit(fn(arg));
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) {
        return -1;
    }
    return WEXITSTATUS(st);
}

struct cap_ctx {
    int dir_fd;
    int ro_fd;
    int sock_fd;
    pid_t parent_pid;
};

static int send_fd(int sock, int fd_to_send)
{
    char byte = 'F';
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));
    return sendmsg(sock, &msg, 0) == 1 ? 0 : -1;
}

static int recv_fd(int sock)
{
    char byte = 0;
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);
    if (recvmsg(sock, &msg, 0) != 1) {
        return -1;
    }
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
        return -1;
    }
    int fd = -1;
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
    return fd;
}

static int child_capmode_checks(void *arg)
{
    struct cap_ctx *ctx = (struct cap_ctx *)arg;
    unsigned int mode = 0;

    CHECK(vos_cap_enter() == 0);
    CHECK(vos_cap_getmode(&mode) == 0 && mode == 1);

    // Global namespace operations blocked with ECAPMODE
    CHECK_ERR(open("/etc/passwd", O_RDONLY), ECAPMODE);
    CHECK_ERR(openat(AT_FDCWD, "hello.txt", O_RDONLY), ECAPMODE);
    CHECK_ERR(openat(ctx->dir_fd, "/etc/passwd", O_RDONLY), ECAPMODE);
    struct stat st;
    CHECK_ERR(stat("/etc/passwd", &st), ECAPMODE);
    CHECK_ERR(chdir("/tmp"), ECAPMODE);
    CHECK_ERR(socket(AF_UNIX, SOCK_STREAM, 0), ECAPMODE);
    CHECK_ERR(kill(ctx->parent_pid, 0), ECAPMODE);
    char *argv[] = {"/bin/true", NULL};
    char *envp[] = {NULL};
    CHECK_ERR(execve("/bin/true", argv, envp), ECAPMODE);

    // Escaping capability directory root blocked
    CHECK_ERR(openat(ctx->dir_fd, "..", O_RDONLY | O_DIRECTORY), ENOTCAPABLE);
    CHECK_ERR(openat(ctx->dir_fd, "sub/../..", O_RDONLY | O_DIRECTORY), ENOTCAPABLE);
    CHECK_ERR(openat(ctx->dir_fd, "abs_link", O_RDONLY), ECAPMODE);

    // Relative lookups inside capability directory work and propagate narrowed rights
    int sub_fd = openat(ctx->dir_fd, "sub/inner.txt", O_RDONLY);
    CHECK(sub_fd >= 0);
    uint64_t r = 0;
    CHECK(vos_cap_rights_get(sub_fd, &r) == 0 && r == CAP_DIR_RO);
    char buf[32] = {0};
    ssize_t n = read(sub_fd, buf, sizeof(buf) - 1);
    CHECK(n > 0 && strcmp(buf, "inner-ok") == 0);
    CHECK_ERR(write(sub_fd, "x", 1), ENOTCAPABLE);
    close(sub_fd);

    // Allowed non-global operations in cap mode
    CHECK(fstat(ctx->ro_fd, &st) == 0 && st.st_size > 0);
    CHECK(kill(getpid(), 0) == 0);

    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);

    int mfd = memfd_create("cap-anon", MFD_ALLOW_SEALING);
    CHECK(mfd >= 0);
    CHECK(ftruncate(mfd, 4096) == 0);
    void *mp = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    CHECK(mp != MAP_FAILED);
    memcpy(mp, "capmem", 7);
    munmap(mp, 4096);
    close(mfd);

    int pfd[2];
    CHECK(pipe2(pfd, O_CLOEXEC) == 0);
    CHECK(write(pfd[1], "P", 1) == 1);
    struct pollfd pf = {.fd = pfd[0], .events = POLLIN};
    CHECK(poll(&pf, 1, 100) == 1 && (pf.revents & POLLIN));
    char ch = 0;
    CHECK(read(pfd[0], &ch, 1) == 1 && ch == 'P');
    close(pfd[0]);
    close(pfd[1]);

    // SCM_RIGHTS over pre-connected AF_UNIX socketpair preserves narrowed rights
    int recv_ro = recv_fd(ctx->sock_fd);
    CHECK(recv_ro >= 0);
    CHECK(vos_cap_rights_get(recv_ro, &r) == 0 && r == CAP_FILE_RO);
    CHECK_ERR(write(recv_ro, "no", 2), ENOTCAPABLE);
    close(recv_ro);

    // Fork inherits capability mode
    pid_t gc = fork();
    CHECK(gc >= 0);
    if (gc == 0) {
        unsigned int m2 = 0;
        if (vos_cap_getmode(&m2) != 0 || m2 != 1) _exit(2);
        errno = 0;
        if (open("/etc/passwd", O_RDONLY) != -1 || errno != ECAPMODE) _exit(3);
        _exit(0);
    }
    int gst = 0;
    CHECK(waitpid(gc, &gst, 0) == gc && WIFEXITED(gst) && WEXITSTATUS(gst) == 0);

    return 0;
}

static int child_ppm_handoff(void *arg)
{
    int fd = *(int *)arg;
    CHECK(vos_cap_enter() == 0);
    char hdr[2] = {0, 0};
    CHECK(read(fd, hdr, 2) == 2 && hdr[0] == 'P' && hdr[1] == '6');
    CHECK_ERR(write(fd, "X", 1), ENOTCAPABLE);
    CHECK_ERR(open("/etc/passwd", O_RDONLY), ECAPMODE);
    return 0;
}

int main(void)
{
    unsigned int mode = 99;
    CHECK(vos_cap_getmode(&mode) == 0 && mode == 0);

    // Prepare temp tree for capability dirfd tests
    char dir_path[] = "/tmp/cap_test_dir";
    char sub_path[] = "/tmp/cap_test_dir/sub";
    char inner_path[] = "/tmp/cap_test_dir/sub/inner.txt";
    char file_path[] = "/tmp/cap_test_dir/hello.txt";
    char link_path[] = "/tmp/cap_test_dir/abs_link";
    unlink(link_path);
    unlink(inner_path);
    unlink(file_path);
    rmdir(sub_path);
    rmdir(dir_path);

    CHECK(mkdir(dir_path, 0755) == 0);
    CHECK(mkdir(sub_path, 0755) == 0);

    int fw = open(file_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fw >= 0);
    CHECK(write(fw, "hello-cap", 9) == 9);
    CHECK(lseek(fw, 0, SEEK_SET) == 0);

    int fi = open(inner_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fi >= 0);
    CHECK(write(fi, "inner-ok", 8) == 8);
    close(fi);

    CHECK(symlink("/etc/passwd", link_path) == 0);

    // 1. Default rights == CAP_ALL
    uint64_t r = 0;
    CHECK(vos_cap_rights_get(fw, &r) == 0 && r == CAP_ALL);

    // 2. Narrow file fd to CAP_FILE_RO (even outside cap_mode)
    CHECK(vos_cap_rights_limit(fw, CAP_FILE_RO) == 0);
    CHECK(vos_cap_rights_get(fw, &r) == 0 && r == CAP_FILE_RO);
    CHECK_ERR(vos_cap_rights_limit(fw, CAP_FILE_RO | CAP_WRITE), ENOTCAPABLE);
    CHECK_ERR(write(fw, "bad", 3), ENOTCAPABLE);
    CHECK_ERR(ftruncate(fw, 0), ENOTCAPABLE);
    errno = 0;
    void *bad_map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fw, 0);
    CHECK(bad_map == MAP_FAILED && errno == ENOTCAPABLE);

    // 3. Narrow dirfd to CAP_DIR_RO
    int dfd = open(dir_path, O_RDONLY | O_DIRECTORY);
    CHECK(dfd >= 0);
    CHECK(vos_cap_rights_limit(dfd, CAP_DIR_RO) == 0);
    CHECK_ERR(openat(dfd, "new.txt", O_WRONLY | O_CREAT, 0644), ENOTCAPABLE);
    CHECK_ERR(openat(dfd, "hello.txt", O_RDWR), ENOTCAPABLE);
    CHECK_ERR(unlinkat(dfd, "hello.txt", 0), ENOTCAPABLE);

    // 4. Capability mode + SCM_RIGHTS + fork inheritance
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(send_fd(sv[0], fw) == 0);

    struct cap_ctx ctx = {
        .dir_fd = dfd,
        .ro_fd = fw,
        .sock_fd = sv[1],
        .parent_pid = getpid(),
    };
    CHECK(run_in_child(child_capmode_checks, &ctx) == 0);
    close(sv[0]);
    close(sv[1]);
    close(dfd);
    close(fw);

    // 5. Shell-opened read-only wallpaper fd handoff into cap_mode child
    int wp = open("/usr/share/vos/wallpapers/dusk.ppm", O_RDONLY);
    CHECK(wp >= 0);
    CHECK(vos_cap_rights_limit(wp, CAP_FILE_RO) == 0);
    CHECK(run_in_child(child_ppm_handoff, &wp) == 0);
    close(wp);

    // Cleanup temp tree
    unlink(link_path);
    unlink(inner_path);
    unlink(file_path);
    rmdir(sub_path);
    rmdir(dir_path);

    printf("[TEST] cap_test: PASS (cap_mode, rights_narrow, dir_confinement, scm_rights, fork_inherit)\n");
    return 0;
}
