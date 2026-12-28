// FILE: user/apps/port_test.c
// Smoke test for ports (docs/ports.md): messages, rights, replies, regions, names, readiness.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "vos_port.h"
#include "vos_qos.h"

#define CHECK(expr) do {                                                        \
    if (!(expr)) {                                                              \
        fprintf(stderr, "port_test: FAIL line %d: %s (errno=%d)\n",             \
                __LINE__, #expr, errno);                                        \
        return 1;                                                               \
    }                                                                           \
} while (0)

#define CHECK_ERR(call, want) do {                                              \
    errno = 0;                                                                  \
    long r_ = (long)(call);                                                     \
    if (r_ != -1 || errno != (want)) {                                          \
        fprintf(stderr, "port_test: FAIL line %d: %s returned %ld errno=%d (want %d)\n", \
                __LINE__, #call, r_, errno, (want));                            \
        return 1;                                                               \
    }                                                                           \
} while (0)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int wait_child(pid_t pid)
{
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) {
        return -1;
    }
    return WEXITSTATUS(st);
}

// 1. Inline data, credentials, descriptors, and a message too large for the buffer
static int test_basic(void)
{
    int rx = port_create(0);
    CHECK(rx >= 0);
    int tx = port_send_right(rx, 0);
    CHECK(tx >= 0);

    int p[2];
    CHECK(pipe(p) == 0);
    char text[] = "hello, port";
    struct port_msg m = port_msg_init(7, text, sizeof(text));
    int32_t carry[1] = {p[1]};
    m.fds = (uint64_t)(uintptr_t)carry;
    m.nfds = 1;
    CHECK(port_send(tx, &m, 0, 0) == 0);

    // Too small: EMSGSIZE, and the message stays queued
    char small[4];
    struct port_msg r = port_msg_init(0, small, 0);
    r.capacity = sizeof(small);
    CHECK_ERR(port_recv(rx, &r, 0, 0), EMSGSIZE);
    CHECK(r.size == sizeof(text) && r.nfds == 1);

    char buf[64];
    int32_t got[4];
    r = port_msg_init(0, buf, 0);
    r.capacity = sizeof(buf);
    r.fds = (uint64_t)(uintptr_t)got;
    r.fd_capacity = 4;
    CHECK(port_recv(rx, &r, 0, 0) == 0);
    CHECK(r.id == 7 && r.size == sizeof(text) && strcmp(buf, text) == 0);
    CHECK(r.pid == getpid() && r.uid == (int32_t)geteuid());
    CHECK(r.nfds == 1 && got[0] >= 0 && got[0] != p[1]);
    CHECK(write(got[0], "x", 1) == 1); // The carried pipe end works
    char c = 0;
    CHECK(read(p[0], &c, 1) == 1 && c == 'x');
    close(got[0]);
    close(p[0]);
    close(p[1]);

    // Empty and nonblocking: EAGAIN; with a timeout: ETIMEDOUT
    CHECK_ERR(port_recv(rx, &r, PORT_NONBLOCK, 0), EAGAIN);
    uint64_t t0 = now_ns();
    CHECK_ERR(port_recv(rx, &r, 0, 20000000ULL), ETIMEDOUT);
    CHECK(now_ns() - t0 >= 15000000ULL);

    // A receive right cannot travel, in a message or through SCM_RIGHTS
    carry[0] = rx;
    m = port_msg_init(1, NULL, 0);
    m.fds = (uint64_t)(uintptr_t)carry;
    m.nfds = 1;
    CHECK_ERR(port_send(tx, &m, 0, 0), EINVAL);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    char ctl[CMSG_SPACE(sizeof(int))];
    struct iovec iov = {.iov_base = "x", .iov_len = 1};
    struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl)};
    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &rx, sizeof(int));
    CHECK_ERR(sendmsg(sv[0], &mh, 0), EINVAL);
    close(sv[0]);
    close(sv[1]);

    // Wrong kinds of rights
    CHECK_ERR(port_recv(tx, &r, PORT_NONBLOCK, 0), EBADF);
    CHECK_ERR(port_send(rx, &m, 0, 0), EBADF);
    CHECK_ERR(port_send_right(tx, 0), EBADF);

    // The queue fills up
    m = port_msg_init(2, NULL, 0);
    for (int i = 0; i < PORT_QUEUE_MAX; i++) {
        CHECK(port_send(tx, &m, 0, 0) == 0);
    }
    CHECK_ERR(port_send(tx, &m, PORT_NONBLOCK, 0), EAGAIN);
    // A short send has no timeout, so PORT_NONBLOCK is the only way to give up on a full queue
    CHECK_ERR(port_send_short_flags(tx, 3, PORT_NONBLOCK, 0, 0, 0, 0), EAGAIN);
    CHECK_ERR(port_send_short_flags(tx, 3, PORT_CLOEXEC, 0, 0, 0, 0), EINVAL);

    // Destroying the port: the queue goes, sends fail with EPIPE, poll reports POLLERR
    close(rx);
    CHECK_ERR(port_send(tx, &m, 0, 0), EPIPE);
    struct pollfd pfd = {.fd = tx, .events = POLLOUT};
    CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLERR));
    close(tx);
    return 0;
}

// 2. Short messages in registers
static int test_short(void)
{
    int rx = port_create(0);
    int tx = port_send_right(rx, 0);
    CHECK(rx >= 0 && tx >= 0);
    CHECK(port_send_short(tx, 42, 1, 0xdeadbeefcafeULL, ~0ULL, 7) == 0);
    uint64_t w[4] = {0};
    CHECK(port_recv_short(rx, 0, w) == 42);
    CHECK(w[0] == 1 && w[1] == 0xdeadbeefcafeULL && w[2] == ~0ULL && w[3] == 7);

    // A long message does not come out as a short one, and stays queued
    char data[40] = {0};
    struct port_msg m = port_msg_init(5, data, sizeof(data));
    CHECK(port_send(tx, &m, 0, 0) == 0);
    CHECK_ERR(port_recv_short(rx, 0, w), EMSGSIZE);
    char buf[64];
    struct port_msg r = port_msg_init(0, buf, 0);
    r.capacity = sizeof(buf);
    CHECK(port_recv(rx, &r, 0, 0) == 0 && r.id == 5);

    // A short message read as a long one: 32 bytes
    CHECK(port_send_short(tx, 9, 10, 20, 30, 40) == 0);
    CHECK(port_recv(rx, &r, 0, 0) == 0 && r.id == 9 && r.size == 32 && (r.flags & PORT_MSG_SHORT));
    uint64_t words[4];
    memcpy(words, buf, sizeof(words));
    CHECK(words[0] == 10 && words[3] == 40);

    close(rx);
    close(tx);
    return 0;
}

// Round trip timing: the server owns its port, the client gets a send right by fork.
static int test_round_trips(void)
{
    int rx = port_create(0);
    int tx = port_send_right(rx, 0);
    int back_rx = port_create(0);
    int back_tx = port_send_right(back_rx, 0);
    CHECK(rx >= 0 && tx >= 0 && back_rx >= 0 && back_tx >= 0);
    const int rounds = 2000;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(back_rx);
        for (int i = 0; i < rounds; i++) {
            uint64_t v[4];
            if (port_recv_short(rx, 0, v) != 1) {
                _exit(2);
            }
            if (port_send_short(back_tx, 2, v[0] + 1, 0, 0, 0) != 0) {
                _exit(3);
            }
        }
        _exit(0);
    }
    close(rx);
    uint64_t t0 = now_ns();
    for (int i = 0; i < rounds; i++) {
        uint64_t v[4];
        CHECK(port_send_short(tx, 1, (uint64_t)i, 0, 0, 0) == 0);
        CHECK(port_recv_short(back_rx, 0, v) == 2 && v[0] == (uint64_t)i + 1);
    }
    uint64_t per = (now_ns() - t0) / rounds;
    CHECK(wait_child(pid) == 0);
    printf("port_test: short round trip %llu ns\n", (unsigned long long)per);
    close(tx);
    close(back_rx);
    close(back_tx);
    return 0;
}

// 3. Calls and replies, a dropped request, and a server that goes away
static int test_call(void)
{
    int rx = port_create(0);
    int tx = port_send_right(rx, 0);
    CHECK(rx >= 0 && tx >= 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(tx);
        for (int i = 0; i < 2; i++) {
            char buf[64];
            struct port_msg r = port_msg_init(0, buf, 0);
            r.capacity = sizeof(buf);
            if (port_recv(rx, &r, 0, 0) != 0 || r.reply < 0) {
                _exit(2);
            }
            if (r.id == 2) {
                close(r.reply); // Drop the request unanswered
                continue;
            }
            for (uint32_t k = 0; k < r.size; k++) {
                buf[k] = (char)(buf[k] >= 'a' && buf[k] <= 'z' ? buf[k] - 32 : buf[k]);
            }
            struct port_msg a = port_msg_init(r.id + 100, buf, r.size);
            if (port_send(r.reply, &a, 0, 0) != 0) {
                _exit(3);
            }
            // The send-once right is spent and its descriptor closed
            if (fcntl(r.reply, F_GETFD) != -1 || errno != EBADF) {
                _exit(4);
            }
        }
        _exit(0);
    }
    close(rx);
    char q[] = "shout";
    char ans[16] = {0};
    struct port_msg req = port_msg_init(1, q, sizeof(q));
    struct port_msg rep = port_msg_init(0, ans, 0);
    rep.capacity = sizeof(ans);
    CHECK(port_call(tx, &req, &rep, 0) == 0);
    CHECK(rep.id == 101 && strcmp(ans, "SHOUT") == 0 && rep.pid == pid);
    req.id = 2;
    CHECK_ERR(port_call(tx, &req, &rep, 0), EPIPE);
    CHECK(wait_child(pid) == 0);
    // The server exited: its receive right is gone
    CHECK_ERR(port_call(tx, &req, &rep, 0), EPIPE);
    close(tx);
    return 0;
}

static uint64_t ports_stat(const char *name)
{
    FILE *f = fopen("/proc/vos/ports", "r");
    char key[32];
    unsigned long long v;
    uint64_t found = 0;
    while (f && fscanf(f, "%31s %llu", key, &v) == 2) {
        if (strcmp(key, name) == 0) {
            found = v;
        }
    }
    if (f) {
        fclose(f);
    }
    return found;
}

// 3b. A request lends its QoS class to the thread serving it until it is answered or dropped,
// and a call hands the waiting server the caller's hart and back (docs/ports.md)
static int test_call_qos(void)
{
    int rx = port_create(0);
    int tx = port_send_right(rx, 0);
    CHECK(rx >= 0 && tx >= 0);
    const int rounds = 2000;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(tx);
        qos_set(0, QOS_BACKGROUND);
        for (int i = 0;; i++) {
            int32_t buf[1];
            struct port_msg r = port_msg_init(0, buf, 0);
            r.capacity = sizeof(buf);
            if (port_recv(rx, &r, 0, 0) != 0) {
                _exit(i >= 3 + rounds ? 0 : 2);
            }
            int32_t eff = qos_get(0, QOS_GET_EFFECTIVE);
            if (r.id == 2) {
                close(r.reply); // Dropped: the loan ends too
            } else {
                struct port_msg a = port_msg_init(r.id, &eff, sizeof(eff));
                if (port_send(r.reply, &a, 0, 0) != 0) {
                    _exit(3);
                }
            }
            // Answered or dropped: back to its own class, unless the next request is already
            // queued and lends it its class (test_queued_qos)
            if (qos_get(0, QOS_GET_EFFECTIVE) != QOS_BACKGROUND) {
                struct pollfd pf = {.fd = rx, .events = POLLIN};
                if (poll(&pf, 1, 0) != 1) {
                    _exit(4);
                }
            }
        }
    }
    close(rx);
    int32_t got = -1;
    struct port_msg req = port_msg_init(1, NULL, 0);
    struct port_msg ans = port_msg_init(0, &got, 0);
    ans.capacity = sizeof(got);
    CHECK(qos_set(0, QOS_USER_INTERACTIVE) == 0);
    CHECK(port_call(tx, &req, &ans, 0) == 0 && got == QOS_USER_INTERACTIVE);
    CHECK(qos_set(0, QOS_UTILITY) == 0);
    CHECK(port_call(tx, &req, &ans, 0) == 0 && got == QOS_UTILITY);
    req.id = 2;
    CHECK_ERR(port_call(tx, &req, &ans, 0), EPIPE);
    CHECK(qos_set(0, QOS_UNSPECIFIED) == 0);
    req.id = 1;
    uint64_t handoffs = ports_stat("handoffs");
    uint64_t t0 = now_ns();
    for (int i = 0; i < rounds; i++) {
        CHECK(port_call(tx, &req, &ans, 0) == 0 && got == QOS_DEFAULT);
    }
    uint64_t per = (now_ns() - t0) / rounds;
    handoffs = ports_stat("handoffs") - handoffs;
    close(tx);
    CHECK(wait_child(pid) == 0);
    printf("port_test: call round trip %llu ns, %llu handoffs in %d calls\n", (unsigned long long)per,
           (unsigned long long)handoffs, rounds);
    // Each call hands the server the hart and the answer hands it back, unless the other side
    // was not yet waiting
    CHECK(handoffs >= (uint64_t)rounds);
    return 0;
}

// 3c. A request that waits in the queue while the server is busy lends the thread that took
// the last message its class, until a receiver takes the next message
static int test_queued_qos(void)
{
    int rx = port_create(0);
    int tx = port_send_right(rx, 0);
    CHECK(rx >= 0 && tx >= 0);
    uint64_t lends = ports_stat("lends");
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(tx);
        qos_set(0, QOS_BACKGROUND);
        struct port_msg r = port_msg_init(0, NULL, 0);
        if (port_recv(rx, &r, 0, 0) != 0) {
            _exit(2);
        }
        // Busy with the first message: the request queued meanwhile lends its class
        int32_t lent = 0;
        for (uint64_t t0 = now_ns(); now_ns() - t0 < 2000000000ULL;) {
            if (qos_get(0, QOS_GET_EFFECTIVE) == QOS_USER_INTERACTIVE) {
                lent = 1;
                break;
            }
        }
        if (port_recv(rx, &r, 0, 0) != 0) {
            _exit(3);
        }
        struct port_msg a = port_msg_init(r.id, &lent, sizeof(lent));
        if (port_send(r.reply, &a, 0, 0) != 0) {
            _exit(4);
        }
        _exit(qos_get(0, QOS_GET_EFFECTIVE) == QOS_BACKGROUND ? 0 : 5);
    }
    close(rx);
    struct port_msg first = port_msg_init(1, NULL, 0);
    CHECK(port_send(tx, &first, 0, 0) == 0);
    struct timespec ts = {0, 50000000};
    nanosleep(&ts, NULL); // The server has taken it and is busy
    int32_t lent = -1;
    struct port_msg req = port_msg_init(2, NULL, 0);
    struct port_msg ans = port_msg_init(0, &lent, 0);
    ans.capacity = sizeof(lent);
    CHECK(qos_set(0, QOS_USER_INTERACTIVE) == 0);
    CHECK(port_call(tx, &req, &ans, 0) == 0);
    CHECK(qos_set(0, QOS_UNSPECIFIED) == 0);
    close(tx);
    CHECK(wait_child(pid) == 0);
    CHECK(lent == 1);
    CHECK(ports_stat("lends") > lends);
    return 0;
}

// 4. Memory regions: copy-on-write, and moved
static int test_region(void)
{
    int rx = port_create(0);
    int tx = port_send_right(rx, 0);
    CHECK(rx >= 0 && tx >= 0);
    const size_t len = 64 * 4096;
    uint8_t *mem = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED);
    for (size_t i = 0; i < len; i++) {
        mem[i] = (uint8_t)(i * 7);
    }
    struct port_msg m = port_msg_init(3, NULL, 0);
    m.region = (uint64_t)(uintptr_t)mem;
    m.region_len = len;
    CHECK(port_send(tx, &m, 0, 0) == 0);
    mem[0] = 0xAA; // After sending: the receiver must still see the old byte

    struct port_msg r = port_msg_init(0, NULL, 0);
    CHECK(port_recv(rx, &r, 0, 0) == 0);
    CHECK((r.flags & PORT_MSG_HAS_REGION) && r.region_len == len && r.region != 0);
    uint8_t *got = (uint8_t *)(uintptr_t)r.region;
    CHECK(got[0] == 0 && got[1] == 7 && got[len - 1] == (uint8_t)((len - 1) * 7));
    got[5] = 0x55; // The receiver's copy is its own
    CHECK(mem[5] == (uint8_t)(5 * 7));
    CHECK(munmap(got, len) == 0);

    // A region in a shared or file mapping is refused
    uint8_t *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED);
    m.region = (uint64_t)(uintptr_t)shared;
    m.region_len = 4096;
    CHECK_ERR(port_send(tx, &m, 0, 0), EINVAL);
    munmap(shared, 4096);

    // Moved: the sender's range is gone afterwards
    m.region = (uint64_t)(uintptr_t)mem;
    m.region_len = len;
    m.flags = PORT_MSG_MOVE;
    CHECK(port_send(tx, &m, 0, 0) == 0);
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK_ERR(write(p[1], mem, 16), EFAULT);
    close(p[0]);
    close(p[1]);
    r = port_msg_init(0, NULL, 0);
    CHECK(port_recv(rx, &r, 0, 0) == 0 && r.region_len == len);
    got = (uint8_t *)(uintptr_t)r.region;
    CHECK(got[0] == 0xAA && got[1] == 7);
    munmap(got, len);
    close(rx);
    close(tx);
    return 0;
}

// 5. Names in the file system, readiness through poll and epoll, and no senders
static int test_names(void)
{
    const char *path = "/tmp/port_test.port";
    unlink(path);
    int rx = port_create(0);
    CHECK(rx >= 0);
    CHECK(port_publish(rx, path, 0600) == 0);
    struct stat st;
    CHECK(stat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600);
    CHECK_ERR(port_publish(rx, path, 0600), EADDRINUSE);
    CHECK_ERR(port_lookup("/tmp/no-such-port", 0), ENOENT);

    int tx = port_lookup(path, PORT_CLOEXEC);
    CHECK(tx >= 0);
    CHECK((fcntl(tx, F_GETFD) & FD_CLOEXEC) != 0);

    int ep = epoll_create1(0);
    CHECK(ep >= 0);
    struct epoll_event ev = {.events = EPOLLIN, .data.fd = rx};
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, rx, &ev) == 0);
    CHECK(epoll_wait(ep, &ev, 1, 0) == 0);
    CHECK(port_send_short(tx, 1, 0, 0, 0, 0) == 0);
    CHECK(epoll_wait(ep, &ev, 1, 1000) == 1 && (ev.events & EPOLLIN));
    uint64_t w[4];
    CHECK(port_recv_short(rx, 0, w) == 1);
    close(ep);

    // A user who may not write the name cannot look it up
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        if (geteuid() == 0 && setuid(1000) != 0) {
            _exit(2);
        }
        _exit(port_lookup(path, 0) == -1 && errno == EACCES ? 0 : 3);
    }
    CHECK(wait_child(pid) == 0);
    close(tx);

    // While published the port has a sender; an unpublished one without rights hangs up
    struct pollfd pfd = {.fd = rx, .events = POLLIN};
    CHECK(poll(&pfd, 1, 0) == 0);
    int rx2 = port_create(0);
    int tx2 = port_send_right(rx2, 0);
    close(tx2);
    pfd.fd = rx2;
    CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP));
    struct port_msg r = port_msg_init(0, NULL, 0);
    CHECK_ERR(port_recv(rx2, &r, 0, 0), EPIPE);
    close(rx2);

    unlink(path);
    close(rx);
    // The name is gone with the port
    CHECK_ERR(port_lookup(path, 0), ENOENT);
    return 0;
}

int main(void)
{
    if (test_basic() || test_short() || test_round_trips() || test_call() || test_call_qos() || test_queued_qos() || test_region() || test_names()) {
        return 1;
    }
    printf("[TEST] port_test: PASS (messages, rights, short, calls, QoS, handoff, regions, names)\n");
    return 0;
}
