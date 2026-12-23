// FILE: user/apps/unix_test.c
// Regression tests for Unix domain sockets and the socket system calls. Usage: unix_test [case]

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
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

#define PATH_OFFSET offsetof(struct sockaddr_un, sun_path)

static const int all_types[] = {SOCK_STREAM, SOCK_SEQPACKET, SOCK_DGRAM};

// A leading '@' makes the address abstract.
static socklen_t make_addr(struct sockaddr_un *un, const char *name)
{
    memset(un, 0, sizeof(*un));
    un->sun_family = AF_UNIX;
    memcpy(un->sun_path, name, strlen(name));
    if (name[0] == '@') {
        un->sun_path[0] = '\0';
        return (socklen_t)(PATH_OFFSET + strlen(name));
    }
    return (socklen_t)(PATH_OFFSET + strlen(name) + 1);
}

static int bind_to(int fd, const char *name)
{
    struct sockaddr_un un;
    socklen_t len = make_addr(&un, name);
    return bind(fd, (struct sockaddr *)&un, len);
}

static int connect_to(int fd, const char *name)
{
    struct sockaddr_un un;
    socklen_t len = make_addr(&un, name);
    return connect(fd, (struct sockaddr *)&un, len);
}

static ssize_t send_to(int fd, const char *text, const char *name)
{
    struct sockaddr_un un;
    socklen_t len = make_addr(&un, name);
    return sendto(fd, text, strlen(text), 0, (struct sockaddr *)&un, len);
}

static int listener(int type, const char *name, int backlog)
{
    int fd = socket(AF_UNIX, type, 0);
    return fd >= 0 && bind_to(fd, name) == 0 && listen(fd, backlog) == 0 ? fd : -1;
}

static int client(int type, const char *name)
{
    int fd = socket(AF_UNIX, type, 0);
    if (connect_to(fd, name) == 0) return fd;
    int err = errno;
    close(fd);
    errno = err;
    return -1;
}

static int is_named(const struct sockaddr_un *un, socklen_t len, const char *name)
{
    struct sockaddr_un want;
    return len == make_addr(&want, name) && memcmp(un, &want, len) == 0;
}

static int events(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN | POLLOUT | POLLRDHUP};
    return poll(&p, 1, 0) < 0 ? -1 : p.revents;
}

static int takes(int fd, const char *text)
{
    char buf[256];
    ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    return n == (ssize_t)strlen(text) && memcmp(buf, text, (size_t)n) == 0;
}

static int puts_to(int fd, const char *text)
{
    return send(fd, text, strlen(text), MSG_NOSIGNAL) == (ssize_t)strlen(text);
}

static int option(int fd, int opt)
{
    int val = -1;
    socklen_t len = sizeof(val);
    return getsockopt(fd, SOL_SOCKET, opt, &val, &len) == 0 && len == sizeof(val) ? val : -1;
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void pause_ms(long ms)
{
    nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000}, NULL);
}

static int child_ok(pid_t pid)
{
    int st = -1;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static ssize_t send_fds(int sock, const char *text, const int *fds, int n, int flags)
{
    union { char buf[CMSG_SPACE(64 * sizeof(int))]; struct cmsghdr align; } ctl = {0};
    struct iovec iov = {(void *)(uintptr_t)text, strlen(text)};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf,
                       .msg_controllen = CMSG_SPACE((size_t)n * sizeof(int))};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
    memcpy(CMSG_DATA(c), fds, (size_t)n * sizeof(int));
    return sendmsg(sock, &m, flags);
}

// Receive up to `room` descriptors. Returns the size of the data, and the count in `*n`.
static ssize_t recv_fds(int sock, char *buf, size_t len, int *fds, int room, int *n, int flags, int *out_flags)
{
    union { char buf[CMSG_SPACE(64 * sizeof(int))]; struct cmsghdr align; } ctl;
    struct iovec iov = {buf, len};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf,
                       .msg_controllen = room ? CMSG_LEN((size_t)room * sizeof(int)) : 0};
    ssize_t got = recvmsg(sock, &m, flags);
    *n = 0;
    if (got < 0) return got;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
        *n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(fds, CMSG_DATA(c), (size_t)*n * sizeof(int));
    }
    if (out_flags) *out_flags = m.msg_flags;
    return got;
}

static int t_pair(void)
{
    int sv[2];
    for (int i = 0; i < 3; i++) {
        CHECK(socketpair(AF_UNIX, all_types[i] | SOCK_CLOEXEC, 0, sv) == 0);
        CHECK(fcntl(sv[0], F_GETFD) == FD_CLOEXEC && !(fcntl(sv[1], F_GETFL) & O_NONBLOCK));
        CHECK(write(sv[0], "ab", 2) == 2 && write(sv[0], "cd", 2) == 2);
        char buf[8];
        CHECK(read(sv[1], buf, sizeof(buf)) == (all_types[i] == SOCK_STREAM ? 4 : 2));
        struct iovec iov[3] = {{(void *)"x", 1}, {(void *)"", 0}, {(void *)"yz", 2}};
        CHECK(writev(sv[1], iov, 3) == 3);
        struct iovec in[2] = {{buf, 1}, {buf + 4, 4}};
        CHECK(readv(sv[0], in, 2) == 3 && buf[0] == 'x' && memcmp(buf + 4, "yz", 2) == 0);
        struct stat st;
        CHECK(fstat(sv[0], &st) == 0 && S_ISSOCK(st.st_mode));
        FAILS(lseek(sv[0], 0, SEEK_SET), ESPIPE);
        close(sv[0]);
        close(sv[1]);
    }
    FAILS(socketpair(AF_INET, SOCK_STREAM, 0, sv), EOPNOTSUPP);
    FAILS(socketpair(AF_UNIX, SOCK_STREAM, 0, (int *)8), EFAULT);
    FAILS(socket(AF_UNIX, SOCK_STREAM, 77), EPROTONOSUPPORT);
    FAILS(socket(AF_UNIX, 9, 0), ESOCKTNOSUPPORT);
    FAILS(socket(AF_UNIX, SOCK_STREAM | 0x100, 0), EINVAL);
    FAILS(socket(99, SOCK_STREAM, 0), EAFNOSUPPORT);
    FAILS(listen(0, 1), ENOTSOCK);
    FAILS(send(99, "", 1, 0), EBADF);
    return 0;
}

static int t_names(void)
{
    umask(027);
    struct sockaddr_un un;
    struct stat st;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    socklen_t len = sizeof(un);
    CHECK(getsockname(s, (struct sockaddr *)&un, &len) == 0 && len == 2 && un.sun_family == AF_UNIX);
    len = sizeof(un);
    FAILS(getpeername(s, (struct sockaddr *)&un, &len), ENOTCONN);
    FAILS(listen(s, 1), EINVAL);
    CHECK(bind_to(s, "sock") == 0);
    CHECK(stat("sock", &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0750);
    FAILS(bind_to(s, "other"), EINVAL);
    FAILS(open("sock", O_RDWR), ENXIO);
    len = sizeof(un);
    CHECK(getsockname(s, (struct sockaddr *)&un, &len) == 0 && is_named(&un, len, "sock"));
    memset(&un, 'x', sizeof(un));
    len = 4; // Truncated, but with the full length
    CHECK(getsockname(s, (struct sockaddr *)&un, &len) == 0 && len == PATH_OFFSET + 5);
    CHECK(memcmp(un.sun_path, "sox", 3) == 0);

    int t = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(bind_to(t, "sock"), EADDRINUSE);
    FAILS(bind_to(t, "missing/sock"), ENOENT);
    FAILS(connect_to(t, "sock"), ECONNREFUSED); // Not listening
    FAILS(connect_to(t, "nothing"), ENOENT);
    close(open("file", O_CREAT | O_WRONLY, 0644));
    FAILS(connect_to(t, "file"), ECONNREFUSED);
    CHECK(listen(s, 1) == 0 && option(s, SO_ACCEPTCONN) == 1 && option(t, SO_ACCEPTCONN) == 0);
    FAILS(connect_to(s, "sock"), EINVAL);
    int d = socket(AF_UNIX, SOCK_DGRAM, 0);
    FAILS(connect_to(d, "sock"), EPROTOTYPE);
    FAILS(listen(d, 1), EOPNOTSUPP);
    FAILS(accept(d, NULL, NULL), EOPNOTSUPP);
    CHECK(rename("sock", "moved") == 0 && symlink("moved", "ln") == 0 && connect_to(t, "ln") == 0);
    FAILS(connect_to(t, "ln"), EISCONN);
    len = sizeof(un);
    CHECK(getpeername(t, (struct sockaddr *)&un, &len) == 0 && is_named(&un, len, "sock"));
    close(s);
    CHECK(stat("moved", &st) == 0); // The node outlives the socket
    FAILS(connect_to(d, "moved"), ECONNREFUSED);
    CHECK(unlink("moved") == 0 && bind_to(d, "moved") == 0);

    // The longest path has no terminator.
    memset(&un, 'p', sizeof(un));
    un.sun_family = AF_UNIX;
    int l = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(bind(l, (struct sockaddr *)&un, sizeof(un)) == 0);
    CHECK(connect(d, (struct sockaddr *)&un, sizeof(un)) == 0);
    FAILS(bind(t, (struct sockaddr *)&un, sizeof(un) + 1), EINVAL);
    un.sun_family = AF_INET;
    FAILS(bind(t, (struct sockaddr *)&un, 10), EINVAL);

    // Abstract names, including zero bytes, and autobind
    int a = listener(SOCK_STREAM, "@abstract", 1);
    CHECK(a >= 0);
    int b = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(bind_to(b, "@abstract"), EADDRINUSE);
    FAILS(connect_to(b, "@abstrac"), ECONNREFUSED);
    CHECK(connect_to(b, "@abstract") == 0);
    un.sun_family = AF_UNIX;
    CHECK(bind(b, (struct sockaddr *)&un, 2) == 0);
    int c = accept(a, (struct sockaddr *)&un, (len = sizeof(un), &len));
    CHECK(c >= 0 && len == 8 && un.sun_path[0] == '\0');
    close(a);
    a = listener(SOCK_STREAM, "@abstract", 1);
    CHECK(a >= 0);
    return 0;
}

static int t_access(void)
{
    CHECK(chmod(".", 0755) == 0);
    int s = listener(SOCK_STREAM, "s", 8);
    CHECK(s >= 0 && chmod("s", 0700) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) _exit(2);
        int c = socket(AF_UNIX, SOCK_STREAM, 0);
        int ok = connect_to(c, "s") == -1 && errno == EACCES && bind_to(c, "no") == -1 && errno == EACCES;
        _exit(!ok);
    }
    CHECK(child_ok(pid) && chmod("s", 0722) == 0);
    pid = fork();
    if (pid == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) _exit(2);
        int c = client(SOCK_STREAM, "s");
        struct ucred uc;
        socklen_t len = sizeof(uc);
        int ok = c >= 0 && getsockopt(c, SOL_SOCKET, SO_PEERCRED, &uc, &len) == 0 && uc.uid == 0 && uc.pid == getppid();
        _exit(!ok || !puts_to(c, "hi"));
    }
    int c = accept(s, NULL, NULL);
    struct ucred uc;
    socklen_t len = sizeof(uc);
    CHECK(c >= 0 && getsockopt(c, SOL_SOCKET, SO_PEERCRED, &uc, &len) == 0);
    CHECK(len == sizeof(uc) && uc.pid == pid && uc.uid == 1000 && uc.gid == 1000 && child_ok(pid));
    CHECK(takes(c, "hi") && recv(c, &uc, 1, 0) == 0);
    return 0;
}

static int t_stream(void)
{
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < 2; i++) {
        int type = all_types[i];
        unlink("s");
        int s = listener(type, "s", 1);
        CHECK(s >= 0 && events(s) == 0);
        FAILS(accept4(s, NULL, NULL, 1), EINVAL);
        fcntl(s, F_SETFL, O_NONBLOCK);
        FAILS(accept(s, NULL, NULL), EAGAIN);
        int un = socket(AF_UNIX, type, 0);
        char ch;
        FAILS(send(un, "x", 1, 0), ENOTCONN);
        FAILS(recv(un, &ch, 1, 0), ENOTCONN);
        CHECK(events(un) == (POLLOUT | POLLHUP));

        // The backlog holds one connection more than requested, as on Linux.
        int c = client(type, "s"), c2 = client(type, "s");
        CHECK(c >= 0 && c2 >= 0 && events(s) == POLLIN);
        fcntl(un, F_SETFL, O_NONBLOCK);
        FAILS(connect_to(un, "s"), EAGAIN);
        CHECK(puts_to(c, "early"));
        struct sockaddr_un from;
        socklen_t len = sizeof(from);
        int a = accept4(s, (struct sockaddr *)&from, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        CHECK(a >= 0 && len == 2 && fcntl(a, F_GETFL) == (O_RDWR | O_NONBLOCK) && fcntl(a, F_GETFD) == FD_CLOEXEC);
        len = sizeof(from);
        CHECK(getsockname(a, (struct sockaddr *)&from, &len) == 0 && is_named(&from, len, "s"));
        CHECK(takes(a, "early") && events(a) == POLLOUT);
        FAILS(recv(a, &ch, 1, 0), EAGAIN);

        // Half-close
        CHECK(puts_to(a, "last") && shutdown(a, SHUT_WR) == 0);
        FAILS(send(a, "x", 1, 0), EPIPE);
        CHECK(events(c) == (POLLIN | POLLOUT | POLLRDHUP) && takes(c, "last") && recv(c, &ch, 1, 0) == 0);
        CHECK(puts_to(c, "back") && takes(a, "back"));
        CHECK(shutdown(c, SHUT_WR) == 0 && (events(c) & POLLHUP) && (events(a) & POLLHUP) && recv(a, &ch, 1, 0) == 0);
        FAILS(shutdown(a, 3), EINVAL);
        close(a);
        close(c);

        // A listener that closes resets the connections it never accepted.
        close(s);
        CHECK((events(c2) & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP));
        CHECK(option(c2, SO_ERROR) == ECONNRESET && option(c2, SO_ERROR) == 0 && recv(c2, &ch, 1, 0) == 0);
        FAILS(send(c2, "x", 1, 0), EPIPE);
        close(c2);
        close(un);
    }

    // Closing with unread data resets the peer, after it has read what was sent.
    int sv[2];
    char ch;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && puts_to(sv[0], "lost") && puts_to(sv[1], "k"));
    close(sv[1]);
    CHECK(takes(sv[0], "k"));
    FAILS(recv(sv[0], &ch, 1, 0), ECONNRESET);
    CHECK(recv(sv[0], &ch, 1, 0) == 0);
    FAILS(sendto(sv[0], "x", 1, 0, (struct sockaddr *)&(struct sockaddr_un){AF_UNIX, "s"}, 4), EISCONN);
    return 0;
}

static volatile sig_atomic_t signals;

static void on_signal(int sig)
{
    signals = signals + sig;
}

static int t_signals(void)
{
    int sv[2];
    char ch;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    close(sv[1]);
    signal(SIGPIPE, on_signal);
    FAILS(send(sv[0], "x", 1, MSG_NOSIGNAL), EPIPE);
    CHECK(signals == 0);
    FAILS(send(sv[0], "x", 1, 0), EPIPE);
    CHECK(signals == SIGPIPE);
    FAILS(write(sv[0], "x", 1), EPIPE);
    CHECK(signals == 2 * SIGPIPE);
    close(sv[0]);

    // A handler interrupts a blocked call unless SA_RESTART is set.
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t parent = getpid();
    for (int restart = 0; restart < 2; restart++) {
        signals = 0;
        struct sigaction sa = {.sa_handler = on_signal, .sa_flags = restart ? SA_RESTART : 0};
        sigaction(SIGUSR1, &sa, NULL);
        pid_t pid = fork();
        if (pid == 0) {
            pause_ms(60);
            kill(parent, SIGUSR1);
            pause_ms(60);
            _exit(restart && !puts_to(sv[1], "r"));
        }
        ssize_t n = recv(sv[0], &ch, 1, 0);
        CHECK(restart ? n == 1 : n == -1 && errno == EINTR);
        CHECK(signals == SIGUSR1 && child_ok(pid));
    }

    // Timeouts
    struct timeval tv = {0, 60000};
    CHECK(setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    long start = now_ms();
    FAILS(recv(sv[0], &ch, 1, 0), EAGAIN);
    CHECK(now_ms() - start >= 59 && now_ms() - start < 2000);
    CHECK(setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0);
    static char big[1 << 20];
    ssize_t n = send(sv[0], big, sizeof(big), 0);
    CHECK(n > 0 && n < (ssize_t)sizeof(big));
    FAILS(send(sv[0], big, 1, 0), EAGAIN);
    return 0;
}

static int t_dgram(void)
{
    int a = socket(AF_UNIX, SOCK_DGRAM, 0), b = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un un;
    socklen_t len = sizeof(un);
    char buf[16];
    CHECK(bind_to(a, "a") == 0 && events(a) == POLLOUT);
    FAILS(send(b, "x", 1, 0), ENOTCONN);
    FAILS(send_to(b, "x", "none"), ENOENT);
    CHECK(send_to(b, "anon", "a") == 4);
    CHECK(recvfrom(a, buf, sizeof(buf), 0, (struct sockaddr *)&un, &len) == 4 && len == 0);
    CHECK(bind_to(b, "@b") == 0 && send_to(b, "one", "a") == 3 && send_to(b, "second", "a") == 6);
    int n = 0;
    CHECK(ioctl(a, FIONREAD, &n) == 0 && n == 3);
    len = sizeof(un);
    CHECK(recvfrom(a, buf, sizeof(buf), 0, (struct sockaddr *)&un, &len) == 3 && is_named(&un, len, "@b"));

    // Truncation, and empty messages
    CHECK(recv(a, buf, 2, MSG_PEEK | MSG_TRUNC) == 6);
    struct iovec iov = {buf, 4};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1};
    CHECK(recvmsg(a, &m, 0) == 4 && m.msg_flags == MSG_TRUNC && memcmp(buf, "seco", 4) == 0);
    FAILS(recv(a, buf, 1, MSG_DONTWAIT), EAGAIN);
    CHECK(connect_to(b, "a") == 0 && send(b, "", 0, 0) == 0 && write(b, "", 0) == 0 && send(b, "z", 1, 0) == 1);
    CHECK(events(a) == (POLLIN | POLLOUT));
    CHECK(recv(a, buf, 4, MSG_DONTWAIT) == 0 && recv(a, buf, 0, MSG_DONTWAIT) == 0 && takes(a, "z"));

    // One datagram per call, whatever its size
    static char big[60000], in[60000];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (char)(i * 7 >> 3);
    CHECK(write(b, big, sizeof(big)) == (ssize_t)sizeof(big) && read(a, in, sizeof(in)) == (ssize_t)sizeof(in));
    CHECK(memcmp(big, in, sizeof(in)) == 0);
    CHECK(option(b, SO_SNDBUF) >= 60000);
    int small = 4096;
    CHECK(setsockopt(b, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0 && option(b, SO_SNDBUF) == 8192);
    FAILS(send(b, big, sizeof(big), 0), EMSGSIZE);

    // Flow control
    int sent = 0;
    while (send(b, big, 1000, MSG_DONTWAIT) == 1000) sent++;
    CHECK(errno == EAGAIN && sent > 2 && sent < 20 && !(events(b) & POLLOUT));
    CHECK(recv(a, in, 1000, 0) == 1000 && (events(b) & POLLOUT));

    // A connected socket accepts messages from its peer only.
    int c = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(connect_to(a, "@b") == 0);
    FAILS(send_to(c, "x", "a"), EPERM);
    FAILS(connect_to(c, "a"), EPERM);
    struct sockaddr none = {.sa_family = AF_UNSPEC};
    CHECK(connect(a, &none, sizeof(none)) == 0 && connect_to(c, "a") == 0);
    FAILS(send(a, "x", 1, 0), ENOTCONN);
    close(a);
    FAILS(send(c, "x", 1, 0), ECONNREFUSED);
    FAILS(send(c, "x", 1, 0), ENOTCONN);

    // Shutting down
    int sv[2];
    signal(SIGPIPE, SIG_DFL); // Only streams raise it
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0 && shutdown(sv[0], SHUT_RDWR) == 0);
    CHECK(recv(sv[0], buf, 1, 0) == 0 && (events(sv[0]) & POLLHUP) && !(events(sv[1]) & POLLHUP));
    FAILS(send(sv[0], "x", 1, 0), EPIPE);
    FAILS(send(sv[1], "x", 1, 0), EPIPE);
    return 0;
}

static int t_flags(void)
{
    int sv[2];
    char buf[16] = {0};
    int n = 0;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && puts_to(sv[0], "abc") && puts_to(sv[0], "def"));
    CHECK(recv(sv[1], buf, 5, MSG_PEEK) == 5 && memcmp(buf, "abcde", 5) == 0);
    CHECK(recv(sv[1], buf, 2, 0) == 2 && recv(sv[1], buf, 9, MSG_PEEK) == 4 && memcmp(buf, "cdef", 4) == 0);
    CHECK(ioctl(sv[1], FIONREAD, &n) == 0 && n == 4);
    CHECK(send(sv[0], "", 0, 0) == 0 && recv(sv[1], buf, 0, 0) == 0 && takes(sv[1], "cdef"));
    FAILS(recv(sv[1], buf, 1, MSG_DONTWAIT), EAGAIN);
    FAILS(recv(sv[1], buf, 1, MSG_DONTWAIT | MSG_PEEK), EAGAIN);

    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 5; i++) {
            pause_ms(10);
            if (!puts_to(sv[0], "12")) _exit(1);
        }
        _exit(0);
    }
    CHECK(recv(sv[1], buf, 8, MSG_WAITALL) == 8 && memcmp(buf, "12121212", 8) == 0 && child_ok(pid));
    close(sv[0]);
    CHECK(recv(sv[1], buf, 8, MSG_WAITALL) == 2 && recv(sv[1], buf, 8, MSG_WAITALL) == 0);
    FAILS(ioctl(sv[1], TIOCGWINSZ, buf), ENOTTY);

    // Bad pointers
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    FAILS(send(sv[0], (void *)8, 4, 0), EFAULT);
    CHECK(puts_to(sv[0], "abcd"));
    FAILS(recv(sv[1], (void *)8, 4, 0), EFAULT);
    FAILS(syscall(SYS_sendmsg, sv[0], (void *)8, 0), EFAULT); // musl itself reads the message
    return 0;
}

static int t_options(void)
{
    int u = socket(AF_UNIX, SOCK_SEQPACKET, 0), t = socket(AF_INET, SOCK_STREAM, 0);
    int on = 1;
    CHECK(option(u, SO_TYPE) == SOCK_SEQPACKET && option(u, SO_DOMAIN) == AF_UNIX && option(u, SO_PROTOCOL) == 0);
    CHECK(option(t, SO_TYPE) == SOCK_STREAM && option(t, SO_DOMAIN) == AF_INET && option(t, SO_PROTOCOL) == IPPROTO_TCP);
    CHECK(option(u, SO_ERROR) == 0 && option(u, SO_PASSCRED) == 0 && option(t, SO_REUSEADDR) == 0);
    CHECK(setsockopt(t, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0 && option(t, SO_REUSEADDR) == 1);
    CHECK(setsockopt(u, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0 && option(u, SO_PASSCRED) == 1);
    CHECK(setsockopt(t, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) == 0);
    FAILS(setsockopt(u, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)), ENOPROTOOPT);
    FAILS(setsockopt(u, SOL_SOCKET, 999, &on, sizeof(on)), ENOPROTOOPT);
    FAILS(setsockopt(u, SOL_SOCKET, SO_TYPE, &on, sizeof(on)), ENOPROTOOPT);
    FAILS(setsockopt(u, SOL_SOCKET, SO_PASSCRED, &on, 1), EINVAL);
    FAILS(setsockopt(0, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)), ENOTSOCK);
    socklen_t len = sizeof(on);
    FAILS(getsockopt(u, SOL_SOCKET, 999, &on, &len), ENOPROTOOPT);
    struct timeval tv = {3, 500000}, got = {0};
    CHECK(setsockopt(u, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0);
    len = sizeof(got);
    CHECK(getsockopt(u, SOL_SOCKET, SO_SNDTIMEO, &got, &len) == 0 && got.tv_sec == 3 && got.tv_usec == 500000);
    tv.tv_usec = 1000000;
    FAILS(setsockopt(u, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)), EDOM);
    struct linger lg = {1, 5};
    CHECK(setsockopt(t, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) == 0);
    struct ucred uc;
    len = sizeof(uc);
    CHECK(getsockopt(u, SOL_SOCKET, SO_PEERCRED, &uc, &len) == 0 && uc.pid == 0 && uc.uid == (uid_t)-1);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &uc, &len) == 0 && uc.pid == getpid());
    return 0;
}

static int t_rights(void)
{
    for (int i = 0; i < 3; i++) {
        int sv[2], p[2], fds[64], n, flags;
        char buf[16];
        CHECK(socketpair(AF_UNIX, all_types[i], 0, sv) == 0 && pipe(p) == 0);

        // The received descriptor refers to the same open file.
        CHECK(send_fds(sv[0], "fd", p, 2, 0) == 2);
        close(p[0]);
        close(p[1]);
        CHECK(recv_fds(sv[1], buf, sizeof(buf), fds, 8, &n, MSG_CMSG_CLOEXEC, &flags) == 2 && n == 2);
        CHECK(!(flags & MSG_CTRUNC) && fcntl(fds[0], F_GETFD) == FD_CLOEXEC);
        CHECK(write(fds[1], "via", 3) == 3 && read(fds[0], buf, 8) == 3);

        // Peeking duplicates the descriptors.
        CHECK(send_fds(sv[0], "p", &fds[1], 1, 0) == 1);
        int q[2];
        CHECK(recv_fds(sv[1], buf, 8, &q[0], 1, &n, MSG_PEEK, NULL) == 1 && n == 1);
        CHECK(recv_fds(sv[1], buf, 8, &q[1], 1, &n, 0, &flags) == 1 && n == 1 && !(flags & MSG_CTRUNC));
        CHECK(fcntl(q[0], F_GETFD) == 0 && q[0] != q[1]);
        close(q[0]);
        close(q[1]);

        // Descriptors without room, and those received by plain reads, are closed.
        CHECK(send_fds(sv[0], "t", (int[]){fds[1], fds[1], fds[1]}, 3, 0) == 1);
        CHECK(recv_fds(sv[1], buf, 8, q, 1, &n, 0, &flags) == 1 && n == 1 && (flags & MSG_CTRUNC));
        close(q[0]);
        CHECK(send_fds(sv[0], "r", &fds[1], 1, 0) == 1 && read(sv[1], buf, 8) == 1);
        CHECK(send_fds(sv[0], "c", &fds[1], 1, 0) == 1);
        CHECK(recv_fds(sv[1], buf, 8, q, 0, &n, 0, &flags) == 1 && (flags & MSG_CTRUNC));

        // So are those in a queue that is closed.
        CHECK(send_fds(sv[0], "q", &fds[1], 1, 0) == 1);
        close(fds[1]);
        CHECK(!(events(fds[0]) & POLLHUP));
        close(sv[1]);
        CHECK(events(fds[0]) & POLLHUP);
        close(fds[0]);
        close(sv[0]);
        CHECK(socketpair(AF_UNIX, all_types[i], 0, sv) == 0);
        FAILS(send_fds(sv[0], "b", (int[]){sv[0], 63}, 2, 0), EBADF);
        FAILS(recv(sv[1], buf, 1, MSG_DONTWAIT), EAGAIN);
        close(sv[0]);
        close(sv[1]);
    }

    // In a stream, descriptors arrive with their own data and end the read.
    int sv[2], fd, n;
    char buf[16];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && puts_to(sv[0], "ab"));
    CHECK(send_fds(sv[0], "cd", sv, 1, 0) == 2 && puts_to(sv[0], "ef"));
    CHECK(recv_fds(sv[1], buf, 1, &fd, 1, &n, 0, NULL) == 1 && n == 0);
    CHECK(recv_fds(sv[1], buf, 16, &fd, 1, &n, MSG_WAITALL, NULL) == 3 && n == 1 && memcmp(buf, "bcd", 3) == 0);
    CHECK(takes(sv[1], "ef") && puts_to(fd, "dup") && takes(sv[1], "dup"));

    // A full descriptor table
    CHECK(send_fds(sv[0], "x", (int[]){0, 0}, 2, 0) == 1);
    while (dup(0) >= 0) {
    }
    close(fd);
    int got[2], flags;
    CHECK(recv_fds(sv[1], buf, 16, got, 2, &n, 0, &flags) == 1 && n == 1 && got[0] == fd && (flags & MSG_CTRUNC));
    return 0;
}

static int recv_cred(int fd, struct ucred *uc, char *buf, size_t len)
{
    union { char buf[CMSG_SPACE(sizeof(struct ucred))]; struct cmsghdr align; } ctl;
    struct iovec iov = {buf, len};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf, .msg_controllen = sizeof(ctl.buf)};
    ssize_t n = recvmsg(fd, &m, MSG_DONTWAIT);
    struct cmsghdr *c = n < 0 ? NULL : CMSG_FIRSTHDR(&m);
    if (!c || c->cmsg_type != SCM_CREDENTIALS || c->cmsg_len != CMSG_LEN(sizeof(*uc))) return -1;
    memcpy(uc, CMSG_DATA(c), sizeof(*uc));
    return (int)n;
}

static ssize_t send_cred(int fd, struct ucred uc)
{
    union { char buf[CMSG_SPACE(sizeof(struct ucred))]; struct cmsghdr align; } ctl = {0};
    struct iovec iov = {(void *)"c", 1};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf, .msg_controllen = sizeof(ctl.buf)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_CREDENTIALS;
    c->cmsg_len = CMSG_LEN(sizeof(uc));
    memcpy(CMSG_DATA(c), &uc, sizeof(uc));
    return sendmsg(fd, &m, 0);
}

static int t_creds(void)
{
    int sv[2], on = 1;
    char buf[8];
    struct ucred uc;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0 && puts_to(sv[0], "p"));
    pid_t pid = fork();
    if (pid == 0) {
        if (!puts_to(sv[0], "root") || setgid(1000) != 0 || setuid(1000) != 0) _exit(2);
        errno = 0;
        int ok = send_cred(sv[0], (struct ucred){getpid(), 0, 1000}) == -1 && errno == EPERM;
        _exit(!ok || send_cred(sv[0], (struct ucred){getpid(), 1000, 1000}) != 1);
    }
    CHECK(child_ok(pid));
    // Data from different senders is never merged.
    CHECK(recv_cred(sv[1], &uc, buf, 8) == 1 && uc.pid == getpid() && uc.uid == 0);
    CHECK(recv_cred(sv[1], &uc, buf, 8) == 4 && uc.pid == pid && uc.uid == 0);
    CHECK(recv_cred(sv[1], &uc, buf, 8) == 1 && uc.pid == pid && uc.uid == 1000 && uc.gid == 1000);
    CHECK(send_cred(sv[0], (struct ucred){1, 5, 6}) == 1 && recv_cred(sv[1], &uc, buf, 8) == 1 && uc.uid == 5);
    return 0;
}

static int t_inet(void)
{
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sin = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, from;
    socklen_t len = sizeof(sin);
    CHECK(bind(a, (struct sockaddr *)&sin, sizeof(sin)) == 0 && getsockname(a, (struct sockaddr *)&sin, &len) == 0);
    struct iovec out[2] = {{(void *)"uni", 3}, {(void *)"form", 4}};
    struct msghdr m = {.msg_name = &sin, .msg_namelen = sizeof(sin), .msg_iov = out, .msg_iovlen = 2};
    CHECK(sendmsg(b, &m, 0) == 7 && sendmsg(b, &m, 0) == 7);
    int n = 0;
    CHECK(ioctl(a, FIONREAD, &n) == 0 && n == 7);
    char x[4], y[2];
    struct iovec in[2] = {{x, 4}, {y, 2}};
    m = (struct msghdr){.msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = in, .msg_iovlen = 2};
    CHECK(recvmsg(a, &m, 0) == 6 && (m.msg_flags & MSG_TRUNC) && memcmp(x, "unif", 4) == 0 && memcmp(y, "or", 2) == 0);
    CHECK(m.msg_namelen == sizeof(from) && from.sin_family == AF_INET);
    CHECK(takes(a, "uniform"));
    CHECK(sendto(b, "", 0, 0, (struct sockaddr *)&sin, sizeof(sin)) == 0 && recv(a, x, 4, 0) == 0);

    // More than one piece of a TCP stream
    int s = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
    sin.sin_port = 0;
    CHECK(bind(s, (struct sockaddr *)&sin, sizeof(sin)) == 0 && listen(s, 1) == 0 && option(s, SO_ACCEPTCONN) == 1);
    CHECK(getsockname(s, (struct sockaddr *)&sin, &len) == 0 && connect(c, (struct sockaddr *)&sin, len) == 0);
    int d = accept(s, (struct sockaddr *)&from, &len);
    CHECK(d >= 0 && len == sizeof(from));
    static char big[100000], got[100000];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (char)(i * 13 >> 4);
    pid_t pid = fork();
    if (pid == 0) _exit(send(c, big, sizeof(big), 0) != (ssize_t)sizeof(big));
    CHECK(recv(d, got, sizeof(got), MSG_WAITALL) == (ssize_t)sizeof(got) && memcmp(big, got, sizeof(got)) == 0);
    CHECK(child_ok(pid));
    struct timeval tv = {0, 30000};
    CHECK(setsockopt(d, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    FAILS(read(d, got, 1), EAGAIN);
    return 0;
}

static int t_mmsg(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    char buf[4][8];
    struct iovec iov[4];
    struct mmsghdr m[4] = {0};
    for (int i = 0; i < 4; i++) {
        iov[i] = (struct iovec){(void *)"message", (size_t)i + 1};
        m[i].msg_hdr.msg_iov = &iov[i];
        m[i].msg_hdr.msg_iovlen = 1;
    }
    CHECK(sendmmsg(sv[0], m, 3, 0) == 3);
    for (int i = 0; i < 4; i++) iov[i] = (struct iovec){buf[i], 8};
    CHECK(recvmmsg(sv[1], m, 4, MSG_WAITFORONE, NULL) == 3 && m[0].msg_len == 1 && m[2].msg_len == 3);
    FAILS(recvmmsg(sv[1], m, 4, MSG_DONTWAIT, NULL), EAGAIN);
    return 0;
}

// A server that forks for each client, while clients connect from several processes.
static int t_server(void)
{
    enum { CLIENTS = 6, ROUNDS = 20 };
    int s = listener(SOCK_STREAM, "srv", 1); // Connecting has to wait
    CHECK(s >= 0);
    pid_t pids[CLIENTS];
    for (int i = 0; i < CLIENTS; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            for (int r = 0; r < ROUNDS; r++) {
                char text[32];
                int len = snprintf(text, sizeof(text), "client %d round %d", i, r), c = client(SOCK_STREAM, "srv");
                char buf[32];
                if (c < 0 || write(c, text, (size_t)len) != len || shutdown(c, SHUT_WR) != 0) _exit(1);
                if (recv(c, buf, sizeof(buf), MSG_WAITALL) != len || memcmp(text, buf, (size_t)len) != 0) _exit(2);
                close(c);
            }
            _exit(0);
        }
    }
    for (int i = 0; i < CLIENTS * ROUNDS; i++) {
        int c = accept(s, NULL, NULL);
        CHECK(c >= 0);
        char buf[32];
        ssize_t n;
        while ((n = read(c, buf, sizeof(buf))) > 0) CHECK(write(c, buf, (size_t)n) == n);
        CHECK(n == 0);
        close(c);
    }
    for (int i = 0; i < CLIENTS; i++) CHECK(child_ok(pids[i]));
    return 0;
}

struct pump {
    int fd;
    size_t total;
    unsigned sum;
};

static void *pump_out(void *arg)
{
    struct pump *p = arg;
    char buf[7000];
    for (size_t done = 0; done < p->total;) {
        size_t n = p->total - done < sizeof(buf) ? p->total - done : 1 + done % sizeof(buf);
        for (size_t i = 0; i < n; i++) p->sum = p->sum * 31 + (unsigned char)(buf[i] = (char)(done + i));
        if (send(p->fd, buf, n, 0) != (ssize_t)n) return NULL;
        done += n;
    }
    shutdown(p->fd, SHUT_WR);
    return p;
}

static void *pump_in(void *arg)
{
    struct pump *p = arg;
    char buf[5000];
    ssize_t n;
    for (;;) {
        struct pollfd pfd = {.fd = p->fd, .events = POLLIN};
        if (poll(&pfd, 1, 5000) != 1) return NULL;
        n = recv(p->fd, buf, 1 + p->total % sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) p->sum = p->sum * 31 + (unsigned char)buf[i];
        p->total += (size_t)n;
    }
    return n == 0 ? p : NULL;
}

static void *block_recv(void *arg)
{
    char ch;
    return (void *)(intptr_t)recv(*(int *)arg, &ch, 1, 0);
}

static int t_threads(void)
{
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct pump p[4] = {{.fd = sv[0], .total = 1000000}, {.fd = sv[1]}, {.fd = sv[1], .total = 700000}, {.fd = sv[0]}};
    pthread_t t[4];
    for (int i = 0; i < 4; i++) CHECK(pthread_create(&t[i], NULL, i % 2 ? pump_in : pump_out, &p[i]) == 0);
    for (int i = 0; i < 4; i++) {
        void *ok = NULL;
        CHECK(pthread_join(t[i], &ok) == 0 && ok);
    }
    CHECK(p[1].total == 1000000 && p[1].sum == p[0].sum && p[3].total == 700000 && p[3].sum == p[2].sum);

    // shutdown() by another thread ends a blocked receive.
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    CHECK(pthread_create(&t[0], NULL, block_recv, &sv[0]) == 0);
    pause_ms(30);
    CHECK(shutdown(sv[0], SHUT_RD) == 0);
    void *ret = &sv;
    CHECK(pthread_join(t[0], &ret) == 0 && ret == NULL);
    return 0;
}

static unsigned long free_ram(void)
{
    struct sysinfo si;
    sysinfo(&si);
    return si.freeram * si.mem_unit;
}

static int churn(int rounds)
{
    static char data[3000];
    for (int i = 0; i < rounds; i++) {
        int sv[2], inner[2], type = all_types[i % 3];
        CHECK(socketpair(AF_UNIX, type, 0, sv) == 0 && socketpair(AF_UNIX, type, 0, inner) == 0);
        CHECK(send(inner[0], data, sizeof(data), 0) == (ssize_t)sizeof(data));
        // Never received: nested sockets, each with data
        CHECK(send_fds(sv[0], "x", inner, 2, 0) == 1 && send_fds(inner[0], "y", &sv[1], 0, 0) == 1);
        close(inner[0]);
        close(inner[1]);
        int s = listener(SOCK_STREAM, "@churn", 4), c = client(SOCK_STREAM, "@churn");
        CHECK(s >= 0 && c >= 0 && puts_to(c, "never accepted"));
        close(i % 2 ? s : c);
        close(i % 2 ? c : s);
        s = socket(AF_UNIX, SOCK_DGRAM, 0);
        CHECK(bind_to(s, "churn") == 0 && send_to(s, "self", "churn") == 4 && unlink("churn") == 0);
        close(s);
        close(sv[0]);
        close(sv[1]);
    }
    return 0;
}

static int t_leaks(void)
{
    // A long chain of sockets that only messages refer to
    int sv[2], prev = -1;
    for (int i = 0; i < 500; i++) {
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        CHECK(prev < 0 || send_fds(sv[0], "n", &prev, 1, 0) == 1);
        close(sv[0]);
        if (prev >= 0) close(prev);
        prev = sv[1];
    }
    close(prev);

    CHECK(churn(300) == 0); // Let the kernel heap reach its working size
    unsigned long before = free_ram();
    CHECK(churn(1500) == 0);
    unsigned long after = free_ram();
    if (before > after && before - after > 512 * 1024) {
        printf("  leaked %lu bytes\n", before - after);
        return 1;
    }
    return 0;
}

// Sockets that only refer to each other through queued descriptors are freed by the collector.
static int make_cycles(int kind)
{
    static char data[2000];
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(send(sv[0], data, sizeof(data), 0) == (ssize_t)sizeof(data));
    if (kind == 0) { // Each end of a pair in the queue of the other
        CHECK(send_fds(sv[0], "a", &sv[0], 1, 0) == 1 && send_fds(sv[1], "b", &sv[1], 1, 0) == 1);
    } else if (kind == 1) { // A socket in its own queue
        CHECK(send_fds(sv[0], "a", &sv[1], 1, 0) == 1);
    } else { // A listener in the queue of a connection it has not accepted
        int l = listener(SOCK_STREAM, "@cycle", 4), c = client(SOCK_STREAM, "@cycle");
        CHECK(l >= 0 && c >= 0 && send_fds(c, "l", &l, 1, 0) == 1);
        close(l);
        close(c);
    }
    close(sv[0]);
    close(sv[1]);
    return 0;
}

static int t_cycles(void)
{
    for (int i = 0; i < 300; i++) CHECK(make_cycles(i % 3) == 0); // Let the heap reach its size
    unsigned long before = free_ram();
    for (int i = 0; i < 1500; i++) CHECK(make_cycles(i % 3) == 0);
    unsigned long after = free_ram();
    if (before > after && before - after > 512 * 1024) {
        printf("  leaked %lu bytes\n", before - after);
        return 1;
    }

    // A socket that can still be received survives collections.
    int a[2], b[2], got, n, flags;
    char buf[16];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    CHECK(send_fds(b[0], "a", &a[0], 1, 0) == 1);
    close(a[0]);
    close(b[0]);
    CHECK(make_cycles(0) == 0 && make_cycles(1) == 0);
    CHECK(recv_fds(b[1], buf, sizeof(buf), &got, 1, &n, 0, &flags) == 1 && n == 1);
    CHECK(write(got, "hi", 2) == 2 && read(a[1], buf, sizeof(buf)) == 2 && !memcmp(buf, "hi", 2));
    close(got);
    close(a[1]);
    close(b[1]);
    return 0;
}

// accept() with a full descriptor table fails with EMFILE and keeps the connection queued.
static int t_emfile(void)
{
    int l = listener(SOCK_STREAM, "@emfile", 4), c = client(SOCK_STREAM, "@emfile");
    CHECK(l >= 0 && c >= 0 && puts_to(c, "queued"));
    int last = -1, fd;
    while ((fd = dup(l)) >= 0) last = fd;
    CHECK(errno == EMFILE && last >= 0);
    FAILS(accept(l, NULL, NULL), EMFILE);
    close(last);
    int a = accept(l, NULL, NULL);
    char buf[16] = {0};
    CHECK(a >= 0 && read(a, buf, sizeof(buf)) == 6 && !memcmp(buf, "queued", 6));
    return 0;
}

static struct sockaddr_in inet_addr4(unsigned a, unsigned b, unsigned c, unsigned d, int port)
{
    return (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(port),
                                .sin_addr.s_addr = htonl(a << 24 | b << 16 | c << 8 | d)};
}

static long ms_since(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
}

static void on_alarm(int sig) { (void)sig; }

// Non-blocking, timed, and interrupted TCP connects through the QEMU network.
static int t_connect(void)
{
    // An echo service that accepts the connection
    struct sockaddr_in echo = inet_addr4(10, 0, 2, 100, 7), refused = inet_addr4(10, 0, 2, 2, 1);
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), err = -1;
    socklen_t len = sizeof(err);
    int r = connect(c, (struct sockaddr *)&echo, sizeof(echo));
    CHECK(r == 0 || errno == EINPROGRESS);
    // The answer may already be here.
    if (r != 0) CHECK(connect(c, (struct sockaddr *)&echo, sizeof(echo)) == -1 && (errno == EALREADY || errno == EISCONN));
    struct pollfd p = {c, POLLOUT, 0};
    CHECK(poll(&p, 1, 5000) == 1 && p.revents == POLLOUT);
    CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0);
    FAILS(connect(c, (struct sockaddr *)&echo, sizeof(echo)), EISCONN);
    char buf[8] = {0};
    p.events = POLLIN;
    CHECK(write(c, "ping", 4) == 4 && poll(&p, 1, 5000) == 1 && read(c, buf, sizeof(buf)) == 4 && !memcmp(buf, "ping", 4));
    close(c);

    // A refused connection reports its error through SO_ERROR, once, and may be tried again.
    c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    r = connect(c, (struct sockaddr *)&refused, sizeof(refused));
    CHECK(r == -1 && (errno == EINPROGRESS || errno == ECONNREFUSED));
    if (errno == EINPROGRESS) {
        p = (struct pollfd){c, POLLOUT, 0};
        CHECK(poll(&p, 1, 5000) == 1 && (p.revents & (POLLOUT | POLLERR)) == (POLLOUT | POLLERR));
        CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == ECONNREFUSED);
    }
    CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0);
    fcntl(c, F_SETFL, 0);
    FAILS(connect(c, (struct sockaddr *)&refused, sizeof(refused)), ECONNREFUSED); // Blocking
    close(c);

    // Nobody answers 10.0.2.99: SO_SNDTIMEO bounds a blocking connect, and signals interrupt it.
    struct sockaddr_in silent = inet_addr4(10, 0, 2, 99, 9);
    c = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = {0, 300000};
    CHECK(setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    FAILS(connect(c, (struct sockaddr *)&silent, sizeof(silent)), EINPROGRESS);
    long ms = ms_since(&t0);
    CHECK(ms >= 250 && ms < 1500);
    FAILS(connect(c, (struct sockaddr *)&silent, sizeof(silent)), EALREADY);
    close(c);

    c = socket(AF_INET, SOCK_STREAM, 0);
    struct sigaction sa = {.sa_handler = on_alarm}; // No SA_RESTART
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval it = {{0, 0}, {0, 200000}};
    setitimer(ITIMER_REAL, &it, NULL);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    FAILS(connect(c, (struct sockaddr *)&silent, sizeof(silent)), EINTR);
    ms = ms_since(&t0);
    CHECK(ms >= 150 && ms < 1500);
    close(c);
    return 0;
}

static const struct { const char *name; int (*fn)(void); } tests[] = {
    {"pair", t_pair}, {"names", t_names}, {"access", t_access}, {"stream", t_stream}, {"signals", t_signals},
    {"dgram", t_dgram}, {"flags", t_flags}, {"options", t_options}, {"rights", t_rights}, {"creds", t_creds},
    {"inet", t_inet}, {"mmsg", t_mmsg}, {"server", t_server}, {"threads", t_threads}, {"leaks", t_leaks},
    {"cycles", t_cycles}, {"emfile", t_emfile},
    {"connect", t_connect},
};

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    static const char *const roots[] = {"/tmp", "/home"};
    int failed = 0, ran = 0;
    for (size_t r = 0; r < 2; r++) {
        for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
            if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
            char dir[64];
            snprintf(dir, sizeof(dir), "%s/u-%s", roots[r], tests[i].name);
            fflush(stdout);
            pid_t pid = fork(); // Contain changes to the working directory, descriptors, and signals
            if (pid == 0) {
                alarm(30);
                if (mkdir(dir, 0755) != 0 || chdir(dir) != 0) {
                    printf("  cannot use %s (errno=%d)\n", dir, errno);
                    _exit(1);
                }
                exit(tests[i].fn());
            }
            int ok = child_ok(pid);
            printf("  %-5s %-8s %s\n", roots[r], tests[i].name, ok ? "ok" : "FAIL");
            failed += !ok;
            ran++;
        }
    }
    printf("[TEST] unix_test: %s (%d/%d)\n", failed ? "FAIL" : "PASS", ran - failed, ran);
    return failed != 0;
}
