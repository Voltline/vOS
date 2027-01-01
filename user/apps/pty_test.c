// FILE: user/apps/pty_test.c
// Regression tests for pseudo-terminals, sessions, and job control. Usage: pty_test [case]

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utmp.h>

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("  %s:%d: %s (errno=%d)\n", __func__, __LINE__, #cond, errno);      \
            return 1;                                                                  \
        }                                                                              \
    } while (0)
#define FAILS(expr, err) CHECK((errno = 0, (expr)) == -1 && errno == (err))

static volatile sig_atomic_t got[NSIG];

static void on_signal(int sig)
{
    got[sig]++;
}

static void catch(int sig)
{
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(sig, &sa, NULL);
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static short poll_one(int fd, short events, int timeout)
{
    struct pollfd p = {.fd = fd, .events = events};
    return poll(&p, 1, timeout) > 0 ? p.revents : 0;
}

static char pending[8192]; // What expect() has read but not matched yet

// fish 4 asks the terminal for its Primary Device Attributes at start and at each prompt, and
// waits up to 10 s for the answer. expect() answers as vterm does (a VT220) and drops the query.
static void answer_da1(int fd)
{
    static const char query[] = "\x1b[0c", reply[] = "\x1b[?62;22c";
    char *at;
    while ((at = strstr(pending, query))) {
        memmove(at, at + strlen(query), strlen(at + strlen(query)) + 1);
        (void)!write(fd, reply, strlen(reply));
    }
}

// Read until `text` appears, and drop everything up to its end. Gives up at end-of-file or after
// five seconds of silence.
static int expect(int fd, const char *text)
{
    size_t n = strlen(pending);
    char *at;
    while (!(at = strstr(pending, text))) {
        ssize_t r = -1;
        if (n + 1 < sizeof(pending) && (poll_one(fd, POLLIN, 5000) & POLLIN)) {
            r = read(fd, pending + n, sizeof(pending) - 1 - n);
        }
        if (r <= 0) {
            printf("  expected \"%s\", got \"%s\"\n", text, pending);
            return 0;
        }
        n += (size_t)r;
        pending[n] = '\0';
        answer_da1(fd);
        n = strlen(pending);
    }
    at += strlen(text);
    memmove(pending, at, strlen(at) + 1);
    return 1;
}

static int same(int fd, const char *text)
{
    char buf[512];
    size_t want = strlen(text), n = 0;
    while (n < want && (poll_one(fd, POLLIN, 2000) & POLLIN)) {
        ssize_t r = read(fd, buf + n, want - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    if (n == want && !memcmp(buf, text, n)) return 1;
    printf("  expected \"%s\", got \"%.*s\"\n", text, (int)n, buf);
    return 0;
}

static int send_text(int fd, const char *text)
{
    return write(fd, text, strlen(text)) == (ssize_t)strlen(text);
}

static int exit_code(pid_t pid)
{
    int status;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void set_raw(int fd, int vmin, int vtime)
{
    struct termios t;
    tcgetattr(fd, &t);
    cfmakeraw(&t);
    t.c_cc[VMIN] = (cc_t)vmin;
    t.c_cc[VTIME] = (cc_t)vtime;
    tcsetattr(fd, TCSANOW, &t);
}

static int test_open(void)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(m >= 0 && isatty(m));
    char name[32];
    CHECK(ptsname_r(m, name, sizeof(name)) == 0 && !strncmp(name, "/dev/pts/", 9));
    FAILS(open(name, O_RDWR | O_NOCTTY), EIO); // Still locked
    CHECK(grantpt(m) == 0 && unlockpt(m) == 0);
    int s = open(name, O_RDWR | O_NOCTTY);
    CHECK(s >= 0 && isatty(s));
    CHECK(ttyname(s) && !strcmp(ttyname(s), name));

    struct stat by_name, by_fd;
    CHECK(stat(name, &by_name) == 0 && fstat(s, &by_fd) == 0);
    CHECK(S_ISCHR(by_name.st_mode) && (by_name.st_mode & 0777) == 0620 && by_name.st_gid == 5);
    CHECK(by_name.st_ino == by_fd.st_ino && by_name.st_rdev == by_fd.st_rdev);
    CHECK(fchmod(s, 0600) == 0 && stat(name, &by_name) == 0 && (by_name.st_mode & 0777) == 0600);

    int m2, s2;
    CHECK(openpty(&m2, &s2, NULL, NULL, NULL) == 0);
    CHECK(strcmp(ttyname(s2), name) != 0);
    CHECK(send_text(m2, "two\n") && send_text(m, "one\n") && same(s, "one\n") && same(s2, "two\n"));
    close(m2);
    close(s2);

    close(m);
    FAILS(open(name, O_RDWR), ENOENT);
    close(s);
    for (int i = 0; i < 300; i++) {
        CHECK(openpty(&m, &s, NULL, NULL, NULL) == 0);
        CHECK(send_text(s, "x") && same(m, "x"));
        close(i % 2 ? m : s);
        close(i % 2 ? s : m);
    }
    return 0;
}

static int test_line(void)
{
    int m, s;
    CHECK(openpty(&m, &s, NULL, NULL, NULL) == 0);
    CHECK(send_text(m, "ab\177c\n") && same(s, "ac\n") && same(m, "ab\b \bc\r\n"));
    CHECK(send_text(m, "one two\027x\r") && same(s, "one x\n"));
    CHECK(send_text(m, "junk\025ok\n") && same(s, "ok\n"));
    CHECK(send_text(m, "a\026\003b\n") && same(s, "a\003b\n")); // VLNEXT
    CHECK(send_text(s, "l1\nl2\n") && expect(m, "l1\r\nl2\r\n"));

    // An unfinished line is not readable; VEOF pushes it out, and alone means end-of-file.
    char buf[64];
    CHECK(send_text(m, "part") && poll_one(s, POLLIN, 50) == 0);
    CHECK(send_text(m, "\004") && same(s, "part"));
    CHECK(send_text(m, "\004") && read(s, buf, sizeof(buf)) == 0);
    CHECK(send_text(m, "L1\nL2\n") && read(s, buf, sizeof(buf)) == 3 && read(s, buf, 2) == 2 && same(s, "\n"));

    int avail = 0;
    CHECK(send_text(m, "12345\n") && ioctl(s, FIONREAD, &avail) == 0 && avail == 6);
    CHECK(tcflush(s, TCIFLUSH) == 0 && poll_one(s, POLLIN, 0) == 0);

    struct termios t;
    CHECK(tcgetattr(s, &t) == 0);
    t.c_lflag &= ~(tcflag_t)ECHO;
    CHECK(tcsetattr(m, TCSAFLUSH, &t) == 0); // The master controls the same settings
    CHECK(tcflush(s, TCIOFLUSH) == 0 && send_text(m, "quiet\n") && same(s, "quiet\n"));
    CHECK(poll_one(m, POLLIN, 20) == 0);
    close(m);
    close(s);
    return 0;
}

static int test_raw(void)
{
    int m, s;
    char buf[64];
    CHECK(openpty(&m, &s, NULL, NULL, NULL) == 0);
    set_raw(s, 1, 0);
    CHECK(send_text(m, "\003a\r") && same(s, "\003a\r") && poll_one(m, POLLIN, 0) == 0);

    set_raw(s, 0, 0);
    CHECK(read(s, buf, 8) == 0);
    set_raw(s, 0, 2);
    double start = now();
    CHECK(read(s, buf, 8) == 0 && now() - start > 0.15 && now() - start < 1.5);

    set_raw(s, 4, 0); // Waits for four bytes, or as many as were asked for
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 4; i++) {
            usleep(20000);
            (void)!write(m, "z", 1);
        }
        _exit(0);
    }
    CHECK(read(s, buf, 8) == 4 && exit_code(pid) == 0);
    CHECK(send_text(m, "pq") && read(s, buf, 2) == 2);
    set_raw(s, 10, 1); // Returns once the line falls silent
    CHECK(send_text(m, "abc") && read(s, buf, 10) == 3);

    CHECK(fcntl(s, F_SETFL, O_NONBLOCK) == 0);
    FAILS(read(s, buf, 8), EAGAIN);
    close(m);
    close(s);
    return 0;
}

static int test_flow(void)
{
    int m, s;
    CHECK(openpty(&m, &s, NULL, NULL, NULL) == 0);
    set_raw(s, 1, 0);
    // Both directions carry more than their buffers.
    for (int dir = 0; dir < 2; dir++) {
        int from = dir ? m : s, to = dir ? s : m;
        const size_t total = 200000;
        pid_t pid = fork();
        if (pid == 0) {
            char out[1000];
            for (size_t done = 0; done < total; done += sizeof(out)) {
                for (size_t i = 0; i < sizeof(out); i++) out[i] = (char)((done + i) % 251);
                if (write(from, out, sizeof(out)) != (ssize_t)sizeof(out)) _exit(1);
            }
            _exit(0);
        }
        char in[3000];
        size_t n = 0;
        while (n < total) {
            ssize_t r = read(to, in, sizeof(in));
            CHECK(r > 0);
            for (ssize_t i = 0; i < r; i++) CHECK((unsigned char)in[i] == (n + (size_t)i) % 251);
            n += (size_t)r;
        }
        CHECK(exit_code(pid) == 0);
    }

    char block[4096] = {0};
    CHECK(fcntl(s, F_SETFL, O_NONBLOCK) == 0 && fcntl(m, F_SETFL, O_NONBLOCK) == 0);
    CHECK(poll_one(s, POLLOUT, 0) == POLLOUT && poll_one(m, POLLOUT, 0) == POLLOUT);
    while (write(s, block, sizeof(block)) > 0) {}
    CHECK(errno == EAGAIN && poll_one(s, POLLOUT, 0) == 0);
    while (write(m, block, sizeof(block)) > 0) {}
    CHECK(errno == EAGAIN && poll_one(m, POLLOUT, 0) == 0);
    CHECK(tcflush(s, TCIOFLUSH) == 0);
    CHECK(poll_one(s, POLLOUT, 0) == POLLOUT && poll_one(m, POLLOUT, 0) == POLLOUT);

    // Ctrl-S stops output and Ctrl-Q resumes it.
    struct termios t;
    tcgetattr(s, &t);
    t.c_iflag |= IXON;
    tcsetattr(s, TCSANOW, &t);
    CHECK(send_text(m, "\023"));
    FAILS(write(s, "x", 1), EAGAIN);
    CHECK(send_text(m, "\021") && send_text(s, "x") && same(m, "x"));
    CHECK(tcflow(s, TCOOFF) == 0 && write(s, "x", 1) == -1 && tcflow(s, TCOON) == 0 && send_text(s, "y") && same(m, "y"));
    close(m);
    close(s);
    return 0;
}

static int test_hangup(void)
{
    int m, s;
    char buf[8];
    CHECK(openpty(&m, &s, NULL, NULL, NULL) == 0);
    CHECK(poll_one(m, POLLIN, 0) == 0);
    CHECK(send_text(s, "bye") && close(s) == 0);
    CHECK(poll_one(m, POLLIN, 0) == (POLLIN | POLLHUP) && same(m, "bye"));
    CHECK(poll_one(m, POLLIN, 0) == POLLHUP);
    FAILS(read(m, buf, sizeof(buf)), EIO);
    char name[32];
    ptsname_r(m, name, sizeof(name));
    s = open(name, O_RDWR | O_NOCTTY); // Opening the slave again revives the pair
    CHECK(s >= 0 && poll_one(m, POLLIN, 0) == 0);

    pid_t pid = fork(); // A blocked reader is released
    if (pid == 0) {
        close(m);
        _exit((int)read(s, buf, sizeof(buf)));
    }
    usleep(30000);
    close(m);
    CHECK(exit_code(pid) == 0);
    CHECK(read(s, buf, sizeof(buf)) == 0 && (poll_one(s, POLLIN, 0) & POLLHUP));
    FAILS(write(s, "x", 1), EIO);
    struct termios t;
    FAILS(tcgetattr(s, &t), EIO);
    close(s);
    return 0;
}

static int session_child(void)
{
    char name[32];
    CHECK(getsid(0) == getpid() && tcgetsid(0) == getpid() && tcgetpgrp(0) == getpid());
    CHECK(ttyname_r(0, name, sizeof(name)) == 0);
    int fd = open("/dev/tty", O_RDWR);
    CHECK(fd >= 0 && !strcmp(ttyname(fd), name));
    close(fd);
    FAILS(setsid(), EPERM);
    FAILS(setpgid(0, 0), EPERM);
    FAILS(tcsetpgrp(0, 1), EPERM);

    // A process other than the leader gives up the terminal only for itself and its children.
    catch(SIGHUP);
    pid_t child = fork();
    if (child == 0) {
        if (ioctl(0, TIOCNOTTY) != 0 || open("/dev/tty", O_RDWR) != -1 || errno != ENXIO) _exit(1);
        if (tcgetpgrp(0) != -1 || errno != ENOTTY || ioctl(0, TIOCNOTTY) != -1) _exit(2);
        pid_t grandchild = fork();
        if (grandchild == 0) _exit(open("/dev/tty", O_RDWR) == -1 && errno == ENXIO ? 0 : 3);
        _exit(exit_code(grandchild));
    }
    CHECK(exit_code(child) == 0 && got[SIGHUP] == 0 && tcgetpgrp(0) == getpid());

    // The leader gives the terminal up for the whole session, then gets it back by opening it.
    CHECK(ioctl(0, TIOCNOTTY) == 0 && got[SIGHUP] == 1);
    FAILS(open("/dev/tty", O_RDWR), ENXIO);
    FAILS(tcgetpgrp(0), ENOTTY);
    fd = open(name, O_RDWR | O_NOCTTY);
    CHECK(fd >= 0 && open("/dev/tty", O_RDWR) == -1);
    int fd2 = open(name, O_RDWR);
    CHECK(fd2 >= 0 && tcgetpgrp(0) == getpid());
    close(fd);
    close(fd2);
    return 0;
}

static int test_session(void)
{
    int m;
    struct winsize ws = {.ws_row = 40, .ws_col = 132};
    pid_t pid = forkpty(&m, NULL, NULL, &ws);
    if (pid == 0) {
        int failed = session_child();
        fflush(stdout);
        _exit(failed);
    }
    CHECK(pid > 0);
    CHECK(ioctl(m, TIOCGWINSZ, &ws) == 0 && ws.ws_row == 40 && ws.ws_col == 132);
    int code = exit_code(pid);
    if (code != 0) expect(m, "(never)");
    CHECK(code == 0);
    close(m);

    // Another session cannot take a terminal that is in use.
    pid = forkpty(&m, NULL, NULL, NULL);
    if (pid == 0) {
        pid_t inner = fork();
        if (inner == 0) {
            setsid();
            _exit(ioctl(0, TIOCSCTTY, 0) == -1 && errno == EPERM && tcgetpgrp(0) == -1 ? 0 : 1);
        }
        _exit(exit_code(inner));
    }
    CHECK(exit_code(pid) == 0);
    close(m);
    return 0;
}

static int test_signals(void)
{
    int m;
    pid_t pid = forkpty(&m, NULL, NULL, NULL);
    if (pid == 0) {
        catch(SIGWINCH);
        catch(SIGINT);
        catch(SIGQUIT);
        printf("ready\n");
        fflush(stdout);
        while (!got[SIGWINCH] || !got[SIGINT] || !got[SIGQUIT]) usleep(1000);
        printf("signals\n");
        fflush(stdout);
        for (;;) pause();
    }
    CHECK(expect(m, "ready"));
    struct winsize ws = {.ws_row = 10, .ws_col = 20};
    CHECK(ioctl(m, TIOCSWINSZ, &ws) == 0 && send_text(m, "\003"));
    CHECK(expect(m, "^C") && send_text(m, "\034") && expect(m, "signals"));
    CHECK(tcgetpgrp(m) == pid);
    close(m); // The session leader dies of SIGHUP
    CHECK(exit_code(pid) == 128 + SIGHUP);

    // When the leader exits, the foreground group gets SIGHUP.
    int p[2];
    CHECK(pipe(p) == 0);
    pid = forkpty(&m, NULL, NULL, NULL);
    if (pid == 0) {
        if (fork() == 0) {
            catch(SIGHUP);
            (void)!write(p[1], "r", 1);
            while (!got[SIGHUP]) usleep(1000);
            (void)!write(p[1], "h", 1);
            _exit(0);
        }
        char c;
        (void)!read(p[0], &c, 1);
        _exit(0);
    }
    CHECK(exit_code(pid) == 0 && same(p[0], "h"));
    close(p[0]);
    close(p[1]);
    close(m);
    return 0;
}

static int jobs_child(void)
{
    int status;
    char c;
    signal(SIGTTOU, SIG_IGN);
    // A background process is stopped when it reads, and continues in the foreground.
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        _exit(read(0, &c, 1) == 1 && c == 'k' ? 0 : 1);
    }
    setpgid(pid, pid);
    CHECK(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTIN);
    CHECK(tcsetpgrp(0, pid) == 0 && tcgetpgrp(0) == pid && kill(-pid, SIGCONT) == 0);
    CHECK(exit_code(pid) == 0);
    CHECK(tcsetpgrp(0, getpid()) == 0);

    // With TOSTOP, so is one that writes.
    struct termios t;
    tcgetattr(0, &t);
    t.c_lflag |= TOSTOP;
    tcsetattr(0, TCSANOW, &t);
    pid = fork();
    if (pid == 0) {
        signal(SIGTTOU, SIG_DFL);
        setpgid(0, 0);
        _exit(write(1, "w", 1) == 1 ? 0 : 1);
    }
    CHECK(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTOU);
    CHECK(kill(pid, SIGKILL) == 0 && exit_code(pid) == 128 + SIGKILL);

    // Moving processes between groups
    FAILS(setpgid(1, 0), ESRCH);
    pid = fork();
    if (pid == 0) {
        execl("/bin/sleep", "sleep", "10", (char *)NULL);
        _exit(127);
    }
    FAILS(setpgid(pid, 1), EPERM);
    usleep(100000);
    FAILS(setpgid(pid, pid), EACCES); // It has called execve()
    kill(pid, SIGKILL);
    CHECK(exit_code(pid) == 128 + SIGKILL);
    return 0;
}

static int test_jobs(void)
{
    int m;
    pid_t pid = forkpty(&m, NULL, NULL, NULL);
    if (pid == 0) {
        int failed = jobs_child();
        fflush(stdout);
        _exit(failed);
    }
    CHECK(send_text(m, "k\n"));
    int code = exit_code(pid);
    if (code != 0) expect(m, "(never)");
    CHECK(code == 0);
    close(m);

    // A stopped group whose last parent exits is woken with SIGHUP and SIGCONT.
    int p[2];
    CHECK(pipe(p) == 0);
    pid = fork();
    if (pid == 0) {
        pid_t child = fork();
        if (child == 0) {
            setpgid(0, 0);
            catch(SIGHUP);
            raise(SIGSTOP);
            (void)!write(p[1], got[SIGHUP] ? "h" : "n", 1);
            _exit(0);
        }
        waitpid(child, NULL, WUNTRACED);
        _exit(0);
    }
    CHECK(exit_code(pid) == 0 && same(p[0], "h"));
    close(p[0]);
    close(p[1]);
    return 0;
}

static int test_bash(void)
{
    int m;
    pid_t pid = forkpty(&m, NULL, NULL, NULL);
    if (pid == 0) {
        setenv("PS1", "ready> ", 1);
        setenv("TERM", "xterm", 1);
        execl("/bin/bash", "bash", "--norc", "-i", (char *)NULL);
        _exit(127);
    }
    CHECK(expect(m, "ready> ") && send_text(m, "tty; echo $((6*7))$((1+1))\r"));
    CHECK(expect(m, "/dev/pts/") && expect(m, "422\r\n") && expect(m, "ready> "));
    CHECK(send_text(m, "cat\r") && usleep(200000) == 0 && send_text(m, "hello\r") && expect(m, "hello\r\nhello\r\n"));
    CHECK(send_text(m, "\032") && expect(m, "Stopped") && expect(m, "ready> "));
    CHECK(send_text(m, "fg\r") && expect(m, "cat\r\n") && usleep(100000) == 0 && send_text(m, "\003") && expect(m, "ready> "));
    CHECK(send_text(m, "echo status=$?\r") && expect(m, "status=130\r\n") && expect(m, "ready> "));
    CHECK(send_text(m, "exit 5\r"));
    CHECK(exit_code(pid) == 5);
    close(m);
    return 0;
}

// fish redraws its command line as it goes, so only output that the typed text does not contain
// is awaited.
static int test_fish(void)
{
    int m;
    struct winsize ws = {.ws_row = 24, .ws_col = 80};
    pid_t pid = forkpty(&m, NULL, NULL, &ws);
    if (pid == 0) {
        setenv("TERM", "xterm", 1);
        execl("/bin/fish", "fish", "-i", "-C",
              "function fish_prompt; echo -n 'ready> '; end; set -g fish_greeting", (char *)NULL);
        _exit(127);
    }
    CHECK(expect(m, "ready> ") && send_text(m, "tty; math 6 \\* 7\r"));
    CHECK(expect(m, "/dev/pts/") && expect(m, "42\r\n") && expect(m, "ready> "));
    CHECK(send_text(m, "sh -c 'echo st\"\"arted; read x; echo got-$x'\r") && expect(m, "started"));
    CHECK(send_text(m, "\032") && expect(m, "has stopped") && expect(m, "ready> "));
    CHECK(send_text(m, "fg\r") && expect(m, "to foreground") && usleep(200000) == 0);
    CHECK(send_text(m, "hi\r") && expect(m, "got-hi") && expect(m, "ready> "));
    ws.ws_col = 100;
    CHECK(ioctl(m, TIOCSWINSZ, &ws) == 0 && usleep(100000) == 0);
    CHECK(send_text(m, "echo cols=$COLUMNS\r") && expect(m, "cols=100") && expect(m, "ready> "));
    CHECK(send_text(m, "exit 7\r"));
    CHECK(exit_code(pid) == 7);
    close(m);
    return 0;
}

static const struct {
    const char *name;
    int (*run)(void);
} tests[] = {
    {"open", test_open},       {"line", test_line},       {"raw", test_raw},   {"flow", test_flow},
    {"hangup", test_hangup},   {"session", test_session}, {"signals", test_signals},
    {"jobs", test_jobs},       {"bash", test_bash},       {"fish", test_fish},
};

int main(int argc, char **argv)
{
    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name)) continue;
        fflush(stdout);
        pending[0] = '\0';
        double start = now();
        if (tests[i].run()) {
            printf("[pty] %s: FAIL\n", tests[i].name);
            failed = 1;
        } else {
            printf("[pty] %s ok (%.2fs)\n", tests[i].name, now() - start);
        }
    }
    printf("[TEST] pty_test: %s\n", failed ? "FAIL" : "PASS");
    return failed;
}
