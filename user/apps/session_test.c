// FILE: user/apps/session_test.c
// Verification test for vsession (Phase 23 step G1): protocol framing, password verification,
// runtime directory ownership, lock/switch/logout, and SO_PEERCRED authorization.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define SOCK_PATH "/tmp/test-session.sock"
#define PROTO_HEADER 8
#define PROTO_MAX 4096

#define SESS_LIST_USERS    0
#define SESS_AUTHENTICATE  1
#define SESS_LOCK          2
#define SESS_LOG_OUT       3
#define SESS_SWITCH_USER     4
#define SESS_GREETER_HELLO   7
#define SESS_CHANGE_PASSWORD 8
#define SESS_ADD_USER        9

#define EV_USER              0
#define EV_AUTH_OK           1
#define EV_AUTH_FAILED       2
#define EV_SHOW_LOGIN        3
#define EV_SHOW_LOCK         4
#define EV_USERS_DONE        5
#define EV_SESSION_ERROR     6
#define EV_OP_OK             7

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

static void w16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void w32(uint8_t *p, uint32_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff; }
static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

struct msg {
    uint8_t b[PROTO_MAX];
    size_t n;
};

static void m_init(struct msg *m, uint16_t op)
{
    memset(m->b, 0, PROTO_HEADER);
    w32(m->b, 1);
    w16(m->b + 4, op);
    m->n = PROTO_HEADER;
}

static void m_str(struct msg *m, const char *s)
{
    size_t l = strlen(s);
    size_t pad = ((l + 3) / 4) * 4;
    w32(m->b + m->n, (uint32_t)l);
    m->n += 4;
    memcpy(m->b + m->n, s, l);
    memset(m->b + m->n + l, 0, pad - l);
    m->n += pad;
}

static int m_send(int fd, struct msg *m)
{
    w16(m->b + 6, (uint16_t)m->n);
    return send(fd, m->b, m->n, 0) == (ssize_t)m->n ? 0 : -1;
}

static int m_recv(int fd, uint8_t *buf, uint16_t *op_out)
{
    struct pollfd pf = {.fd = fd, .events = POLLIN};
    if (poll(&pf, 1, 3000) <= 0) {
        return -1;
    }
    ssize_t n = recv(fd, buf, PROTO_MAX, 0);
    if (n < PROTO_HEADER) {
        return -1;
    }
    if (op_out) {
        *op_out = r16(buf + 4);
    }
    return (int)n;
}

static int connect_sock(void)
{
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int query_logged_in(int fd, uid_t target_uid)
{
    struct msg m;
    m_init(&m, SESS_LIST_USERS);
    if (m_send(fd, &m) != 0) {
        return -1;
    }
    int found = -1;
    uint8_t buf[PROTO_MAX];
    for (;;) {
        uint16_t op = 0;
        if (m_recv(fd, buf, &op) < 0) {
            return -1;
        }
        if (op == EV_USERS_DONE) {
            break;
        }
        if (op == EV_USER) {
            uid_t uid = r32(buf + 8);
            int logged = (int)r32(buf + 12);
            if (uid == target_uid) {
                found = logged;
            }
        }
    }
    return found;
}

int main(void)
{
    unlink(SOCK_PATH);
    pid_t daemon = fork();
    CHECK(daemon >= 0);
    if (daemon == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, 1);
            close(devnull);
        }
        execl("/usr/sbin/vsession", "vsession",
              "--socket", SOCK_PATH, "--no-display", "--no-spawn", (char *)NULL);
        _exit(127);
    }

    int fd = -1;
    for (int i = 0; i < 40; i++) {
        fd = connect_sock();
        if (fd >= 0) {
            break;
        }
        usleep(50000);
    }
    CHECK(fd >= 0);

    uint8_t buf[PROTO_MAX];
    uint16_t op = 0;
    struct msg m;

    // 1. GREETER_HELLO receives SHOW_LOGIN.
    m_init(&m, SESS_GREETER_HELLO);
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_SHOW_LOGIN);

    // 2. LIST_USERS reports root and vos (not logged in yet).
    CHECK(query_logged_in(fd, 0) == 0);
    CHECK(query_logged_in(fd, 1000) == 0);

    // 3. Wrong password fails.
    m_init(&m, SESS_AUTHENTICATE);
    m_str(&m, "vos");
    m_str(&m, "wrongpass");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_AUTH_FAILED);

    // 4. Right password succeeds and creates /run/user/1000 (0700, owner 1000).
    m_init(&m, SESS_AUTHENTICATE);
    m_str(&m, "vos");
    m_str(&m, "vos");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= 12 && op == EV_AUTH_OK && r32(buf + 8) == 1000);
    struct stat st;
    CHECK(stat("/run/user/1000", &st) == 0 && st.st_uid == 1000 && (st.st_mode & 0777) == 0700);
    CHECK(query_logged_in(fd, 1000) == 1);

    // 5. LOCK sends SHOW_LOCK(1000, "vos") to greeter.
    m_init(&m, SESS_LOCK);
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= 16 && op == EV_SHOW_LOCK && r32(buf + 8) == 1000);

    // 6. SWITCH_USER sends SHOW_LOGIN while keeping vos logged in.
    m_init(&m, SESS_SWITCH_USER);
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_SHOW_LOGIN);
    CHECK(query_logged_in(fd, 1000) == 1);

    // 7. SO_PEERCRED: non-root user cannot AUTHENTICATE, but can LOG_OUT its own session.
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            _exit(2);
        }
        int cfd = connect_sock();
        if (cfd < 0) {
            _exit(3);
        }
        struct msg cm;
        m_init(&cm, SESS_AUTHENTICATE);
        m_str(&cm, "root");
        m_str(&cm, "vos");
        if (m_send(cfd, &cm) != 0) {
            _exit(4);
        }
        uint8_t cb[PROTO_MAX];
        uint16_t cop = 0;
        if (m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(5);
        }
        m_init(&cm, SESS_LOG_OUT);
        if (m_send(cfd, &cm) != 0) {
            _exit(6);
        }
        close(cfd);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    // Child sends SESS_LOG_OUT and exits without waiting for a reply; poll briefly until vsession handles it.
    int logged = -1;
    for (int i = 0; i < 200; i++) {
        logged = query_logged_in(fd, 1000);
        if (logged == 0) {
            break;
        }
        usleep(10000);
    }
    CHECK(logged == 0);

    // 8. ADD_USER: non-root rejected, root creates stest, authenticate works.
    pid_t nonroot = fork();
    CHECK(nonroot >= 0);
    if (nonroot == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            _exit(2);
        }
        int cfd = connect_sock();
        if (cfd < 0) {
            _exit(3);
        }
        struct msg cm;
        m_init(&cm, SESS_ADD_USER);
        m_str(&cm, "nope");
        m_str(&cm, "Nope");
        m_str(&cm, "pass1");
        if (m_send(cfd, &cm) != 0) {
            _exit(4);
        }
        uint8_t cb[PROTO_MAX];
        uint16_t cop = 0;
        if (m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(5);
        }
        close(cfd);
        _exit(0);
    }
    CHECK(waitpid(nonroot, &status, 0) == nonroot && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    m_init(&m, SESS_ADD_USER);
    m_str(&m, "stest");
    m_str(&m, "Session Test");
    m_str(&m, "initpw1");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= 12 && op == EV_OP_OK);
    uid_t stest_uid = r32(buf + 8);
    CHECK(stest_uid >= 1001);

    m_init(&m, SESS_AUTHENTICATE);
    m_str(&m, "stest");
    m_str(&m, "initpw1");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= 12 && op == EV_AUTH_OK && r32(buf + 8) == stest_uid);

    // 9. CHANGE_PASSWORD as stest: wrong old password rejected, right one succeeds.
    pid_t chpw = fork();
    CHECK(chpw >= 0);
    if (chpw == 0) {
        if (setgid(100) != 0 || setuid(stest_uid) != 0) {
            _exit(2);
        }
        int cfd = connect_sock();
        if (cfd < 0) {
            _exit(3);
        }
        struct msg cm;
        uint8_t cb[PROTO_MAX];
        uint16_t cop = 0;
        m_init(&cm, SESS_CHANGE_PASSWORD);
        m_str(&cm, "wrongold");
        m_str(&cm, "newpw2");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(4);
        }
        m_init(&cm, SESS_CHANGE_PASSWORD);
        m_str(&cm, "initpw1");
        m_str(&cm, "newpw2");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < 12 || cop != EV_OP_OK) {
            _exit(5);
        }
        m_init(&cm, SESS_LOG_OUT);
        (void)m_send(cfd, &cm);
        close(cfd);
        _exit(0);
    }
    CHECK(waitpid(chpw, &status, 0) == chpw && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    // LOG_OUT emits EV_SHOW_LOGIN to the greeter socket (fd).
    CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_SHOW_LOGIN);

    m_init(&m, SESS_AUTHENTICATE);
    m_str(&m, "stest");
    m_str(&m, "newpw2");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= 12 && op == EV_AUTH_OK && r32(buf + 8) == stest_uid);

    close(fd);
    kill(daemon, SIGTERM);
    waitpid(daemon, NULL, 0);
    unlink(SOCK_PATH);
    printf("[TEST] session_test: PASS\n");
    return 0;
}
