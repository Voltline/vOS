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
#define SESS_DELETE_USER     11
#define SESS_SET_FULL_NAME   12
#define SESS_SET_USER_PICTURE 13
#define SESS_SET_ADMIN        14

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

static void m_i32(struct msg *m, int32_t v)
{
    w32(m->b + m->n, (uint32_t)v);
    m->n += 4;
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

    // 10. E4: SET_FULL_NAME as stest (self allowed, other denied).
    pid_t fn_pid = fork();
    CHECK(fn_pid >= 0);
    if (fn_pid == 0) {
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
        m_init(&cm, SESS_SET_FULL_NAME);
        m_str(&cm, "vos");
        m_str(&cm, "Blocked");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(4);
        }
        m_init(&cm, SESS_SET_FULL_NAME);
        m_str(&cm, "stest");
        m_str(&cm, "Renamed Tester");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < 12 || cop != EV_OP_OK) {
            _exit(5);
        }
        close(cfd);
        _exit(0);
    }
    CHECK(waitpid(fn_pid, &status, 0) == fn_pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    m_init(&m, SESS_LIST_USERS);
    CHECK(m_send(fd, &m) == 0);
    int saw_renamed = 0;
    for (;;) {
        ssize_t rn = m_recv(fd, buf, &op);
        CHECK(rn >= PROTO_HEADER);
        if (op == EV_USERS_DONE) {
            break;
        }
        if (op == EV_USER && r32(buf + 8) == stest_uid) {
            size_t o = 16;
            uint32_t nlen = r32(buf + o);
            o += 4 + ((nlen + 3U) & ~3U);
            uint32_t flen = r32(buf + o);
            o += 4;
            if (flen == strlen("Renamed Tester") &&
                memcmp(buf + o, "Renamed Tester", flen) == 0) {
                saw_renamed = 1;
            }
        }
    }
    CHECK(saw_renamed == 1);

    // 11. E4: SET_USER_PICTURE (PNG, .vicon replacement, clear, permission checks).
    const char *tmp_png = "/tmp/stest-pic.png";
    const uint8_t mini_png[] = {
        0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
        0x00, 0x00, 0x00, 0x0d, 'I', 'H', 'D', 'R',
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53,
        0xde, 0x00, 0x00, 0x00, 0x00, 'I', 'E', 'N',
        'D', 0xae, 0x42, 0x60, 0x82,
    };
    int pfd = open(tmp_png, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    CHECK(pfd >= 0 && write(pfd, mini_png, sizeof(mini_png)) == (ssize_t)sizeof(mini_png));
    close(pfd);

    pid_t pic_pid = fork();
    CHECK(pic_pid >= 0);
    if (pic_pid == 0) {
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
        m_init(&cm, SESS_SET_USER_PICTURE);
        m_str(&cm, "vos");
        m_str(&cm, tmp_png);
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(4);
        }
        m_init(&cm, SESS_SET_USER_PICTURE);
        m_str(&cm, "stest");
        m_str(&cm, "/etc/shadow");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(5);
        }
        m_init(&cm, SESS_SET_USER_PICTURE);
        m_str(&cm, "stest");
        m_str(&cm, tmp_png);
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < 12 || cop != EV_OP_OK) {
            _exit(6);
        }
        close(cfd);
        _exit(0);
    }
    CHECK(waitpid(pic_pid, &status, 0) == pic_pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct stat pst;
    CHECK(stat("/var/lib/vos/users/stest.png", &pst) == 0 && (pst.st_mode & 0444) == 0444);

    // Replace with .vicon and ensure stale .png is removed.
    m_init(&m, SESS_SET_USER_PICTURE);
    m_str(&m, "stest");
    m_str(&m, "/usr/share/vos/pictures/planet.vicon");
    CHECK(m_send(fd, &m) == 0 && m_recv(fd, buf, &op) >= 12 && op == EV_OP_OK);
    CHECK(stat("/var/lib/vos/users/stest.vicon", &pst) == 0);
    CHECK(stat("/var/lib/vos/users/stest.png", &pst) != 0);

    // Clear picture.
    m_init(&m, SESS_SET_USER_PICTURE);
    m_str(&m, "stest");
    m_str(&m, "");
    CHECK(m_send(fd, &m) == 0 && m_recv(fd, buf, &op) >= 12 && op == EV_OP_OK);
    CHECK(stat("/var/lib/vos/users/stest.vicon", &pst) != 0);
    unlink(tmp_png);

    // 12. E4: DELETE_USER (non-root denied, root denied, delete stest + home).
    pid_t del_nr = fork();
    CHECK(del_nr >= 0);
    if (del_nr == 0) {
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
        m_init(&cm, SESS_DELETE_USER);
        m_str(&cm, "vos");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(4);
        }
        close(cfd);
        _exit(0);
    }
    CHECK(waitpid(del_nr, &status, 0) == del_nr && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    m_init(&m, SESS_DELETE_USER);
    m_str(&m, "root");
    CHECK(m_send(fd, &m) == 0 && m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_SESSION_ERROR);

    // 12b. F4: SESS_SET_ADMIN (grant/revoke wheel, auth checks, last-admin guard).
    m_init(&m, SESS_SET_ADMIN);
    m_i32(&m, 1);
    m_str(&m, "stest");
    m_str(&m, "");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_OP_OK);

    // Wheel member with wrong password must be rejected.
    pid_t apw = fork();
    CHECK(apw >= 0);
    if (apw == 0) {
        if (setgid(100) != 0 || setuid(stest_uid) != 0) {
            _exit(2);
        }
        int cfd = connect_sock();
        if (cfd < 0) _exit(3);
        struct msg cm;
        uint8_t cb[PROTO_MAX];
        uint16_t cop = 0;
        m_init(&cm, SESS_SET_ADMIN);
        m_i32(&cm, 0);
        m_str(&cm, "stest");
        m_str(&cm, "wrong-pw");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(4);
        }
        close(cfd);
        _exit(0);
    }
    CHECK(waitpid(apw, &status, 0) == apw && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Revoke admin from stest as root.
    m_init(&m, SESS_SET_ADMIN);
    m_i32(&m, 0);
    m_str(&m, "stest");
    m_str(&m, "");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_OP_OK);

    // Non-admin user must be denied.
    pid_t nadm = fork();
    CHECK(nadm >= 0);
    if (nadm == 0) {
        if (setgid(100) != 0 || setuid(stest_uid) != 0) {
            _exit(2);
        }
        int cfd = connect_sock();
        if (cfd < 0) _exit(3);
        struct msg cm;
        uint8_t cb[PROTO_MAX];
        uint16_t cop = 0;
        m_init(&cm, SESS_SET_ADMIN);
        m_i32(&cm, 1);
        m_str(&cm, "stest");
        m_str(&cm, "stest-pass");
        if (m_send(cfd, &cm) != 0 || m_recv(cfd, cb, &cop) < PROTO_HEADER || cop != EV_SESSION_ERROR) {
            _exit(4);
        }
        close(cfd);
        _exit(0);
    }
    CHECK(waitpid(nadm, &status, 0) == nadm && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Last-admin guard: vos is the only remaining wheel member and cannot be removed.
    m_init(&m, SESS_SET_ADMIN);
    m_i32(&m, 0);
    m_str(&m, "vos");
    m_str(&m, "");
    CHECK(m_send(fd, &m) == 0);
    CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER && op == EV_SESSION_ERROR);

    m_init(&m, SESS_DELETE_USER);
    m_str(&m, "stest");
    m_i32(&m, 1); // remove_home = 1
    CHECK(m_send(fd, &m) == 0);
    do {
        CHECK(m_recv(fd, buf, &op) >= PROTO_HEADER);
    } while (op == EV_SHOW_LOGIN);
    CHECK(op == EV_OP_OK);
    CHECK(stat("/home/stest", &pst) != 0);
    CHECK(query_logged_in(fd, stest_uid) == -1);

    close(fd);
    kill(daemon, SIGTERM);
    waitpid(daemon, NULL, 0);
    unlink(SOCK_PATH);

    // 13. E4: autologin=<name> from desktop.conf.
    const char *auto_conf = "/tmp/test-autologin.conf";
    const char *auto_sock = "/tmp/test-autologin.sock";
    FILE *af = fopen(auto_conf, "w");
    CHECK(af != NULL);
    fprintf(af, "# test config\nautologin=vos\n");
    fclose(af);
    unlink(auto_sock);
    pid_t apid = fork();
    CHECK(apid >= 0);
    if (apid == 0) {
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            close(dn);
        }
        execl("/usr/sbin/vsession", "vsession", "--socket", auto_sock,
              "--desktop-conf", auto_conf, "--no-display", "--no-spawn", (char *)NULL);
        _exit(127);
    }
    int afd = -1;
    for (int i = 0; i < 100; i++) {
        afd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (afd >= 0) {
            struct sockaddr_un addr;
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", auto_sock);
            if (connect(afd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                break;
            }
            close(afd);
            afd = -1;
        }
        usleep(20000);
    }
    CHECK(afd >= 0);
    CHECK(query_logged_in(afd, 1000) == 1);
    close(afd);
    kill(apid, SIGTERM);
    waitpid(apid, NULL, 0);
    unlink(auto_sock);
    unlink(auto_conf);

    printf("[TEST] session_test: PASS\n");
    return 0;
}
