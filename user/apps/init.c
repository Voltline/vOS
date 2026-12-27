// FILE: user/apps/init.c
// /sbin/init: sets up the system, runs login on the console, and reaps orphans.
// When a session ends, login starts again. SIGTERM reboots, SIGUSR1 and SIGUSR2 power off
// (the convention of BusyBox `reboot`, `halt`, and `poweroff`).

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t shutdown_signal;

static void on_shutdown(int sig)
{
    shutdown_signal = sig;
}

static void shut_down(int how)
{
    signal(SIGTERM, SIG_IGN);
    kill(-1, SIGCONT);
    kill(-1, SIGTERM);
    for (int i = 0; i < 20 && waitpid(-1, NULL, WNOHANG) >= 0; i++) {
        usleep(50000);
    }
    kill(-1, SIGKILL);
    sync();
    if (how != RB_POWER_OFF) {
        reboot(how);
    }
    // To power off, init exits: the kernel then reports its state and turns the machine off.
}

static void set_hostname(void)
{
    char name[65];
    FILE *f = fopen("/etc/hostname", "r");
    if (f && fgets(name, sizeof(name), f)) {
        name[strcspn(name, "\n")] = '\0';
        sethostname(name, strlen(name));
    }
    if (f) {
        fclose(f);
    }
}

// A serial line does not report its size, so ask the terminal: move the cursor to the far
// corner and request its position. Terminals that do not answer keep the default of 80x24.
static void detect_window_size(void)
{
    struct termios old, raw;
    if (tcgetattr(0, &old) != 0) {
        return;
    }
    raw = old;
    cfmakeraw(&raw);
    tcsetattr(0, TCSANOW, &raw);
    const char query[] = "\0337\033[999;999H\033[6n\0338";
    (void)!write(1, query, sizeof(query) - 1);

    char reply[32];
    size_t len = 0;
    struct pollfd pf = {.fd = 0, .events = POLLIN};
    while (len + 1 < sizeof(reply) && poll(&pf, 1, 100) > 0 && read(0, &reply[len], 1) == 1) {
        if (reply[len++] == 'R') {
            break;
        }
    }
    reply[len] = '\0';
    int rows, cols;
    if (sscanf(reply, "\033[%d;%dR", &rows, &cols) == 2 && rows > 0 && cols > 0) {
        struct winsize ws = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols};
        ioctl(0, TIOCSWINSZ, &ws);
    }
    tcsetattr(0, TCSANOW, &old);
}

// Runs the boot script /etc/rc, if there is one, and waits for it.
static void run_rc(void)
{
    if (access("/etc/rc", R_OK) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
        execl("/bin/sh", "sh", "/etc/rc", (char *)NULL);
        _exit(127);
    }
    while (pid > 0 && waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
    }
}

// Starts /sbin/launchd as a child of init and waits briefly for /run/launchd.ready.
static pid_t start_launchd(void)
{
    if (access("/sbin/launchd", X_OK) != 0) {
        return -1;
    }
    unlink("/run/launchd.ready");
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGTERM, SIG_DFL);
        signal(SIGUSR1, SIG_DFL);
        signal(SIGUSR2, SIG_DFL);
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) {
                close(fd);
            }
        }
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
        execl("/sbin/launchd", "launchd", (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        return -1;
    }
    for (int i = 0; i < 150; i++) {
        if (access("/run/launchd.ready", F_OK) == 0) {
            break;
        }
        if (waitpid(pid, NULL, WNOHANG) == pid) {
            return -1;
        }
        usleep(20000);
    }
    return pid;
}

// Copies /etc/issue to the console, as getty does before the login prompt, with getty's escapes
// for the system: \s (name), \n (host name), \r (release), and \m (machine).
static void print_issue(void)
{
    int fd = open("/etc/issue", O_RDONLY);
    if (fd < 0) {
        return;
    }
    char text[4096];
    ssize_t len = read(fd, text, sizeof(text));
    close(fd);
    struct utsname u;
    if (len <= 0 || uname(&u) < 0) {
        return;
    }
    for (ssize_t i = 0; i < len; i++) {
        const char *field = NULL;
        if (text[i] == '\\' && i + 1 < len) {
            switch (text[i + 1]) {
            case 's': field = u.sysname; break;
            case 'n': field = u.nodename; break;
            case 'r': field = u.release; break;
            case 'm': field = u.machine; break;
            case '\\': field = "\\"; break;
            }
        }
        if (field) {
            (void)!write(1, field, strlen(field));
            i++;
        } else {
            (void)!write(1, &text[i], 1);
        }
    }
}

// Starts a session on the console: /bin/login, or root's shell if there is no login program.
static pid_t start_session(const struct termios *tty_mode)
{
    pid_t pid = fork();
    if (pid != 0) {
        return pid;
    }
    signal(SIGTERM, SIG_DFL);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
    setsid();
    ioctl(0, TIOCSCTTY, 1);
    if (tty_mode) {
        tcsetattr(0, TCSANOW, tty_mode); // The last session may have left the terminal raw
    }
    setenv("TERM", "xterm", 1);
    setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
    if (access("/bin/login", X_OK) == 0) {
        print_issue();
        execl("/bin/login", "login", (char *)NULL);
    }

    const struct passwd *pw = getpwuid(0);
    const char *shell = pw && pw->pw_shell[0] ? pw->pw_shell : "/bin/sh";
    setenv("HOME", pw ? pw->pw_dir : "/", 1);
    setenv("USER", "root", 1);
    setenv("LOGNAME", "root", 1);
    setenv("SHELL", shell, 1);
    setenv("TERM", "xterm", 1);
    setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
    if (chdir(getenv("HOME")) != 0) {
        (void)!chdir("/");
    }
    const char *name = strrchr(shell, '/');
    char argv0[64];
    snprintf(argv0, sizeof(argv0), "-%s", name ? name + 1 : shell); // A leading '-' requests a login shell
    execl(shell, argv0, (char *)NULL);
    execl("/bin/vsh", "vsh", (char *)NULL);
    perror("init: cannot start a shell");
    _exit(1);
}

int main(void)
{
    if (getpid() != 1) {
        fprintf(stderr, "init: must be run as process 1\n");
        return 1;
    }
    struct sigaction sa = {.sa_handler = on_shutdown};
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);

    set_hostname();
    run_rc();
    struct timespec launchd_started = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &launchd_started);
    pid_t launchd_pid = start_launchd();
    // When the desktop runs and /etc/vos/no-console is present, leave the serial console idle.
    bool console_enabled = !(access("/dev/fb0", F_OK) == 0 &&
                             access("/etc/vos/no-desktop", F_OK) != 0 &&
                             access("/etc/vos/no-console", F_OK) == 0);
    if (!console_enabled) {
        while (!shutdown_signal) {
            pid_t pid = waitpid(-1, NULL, 0);
            if (pid == launchd_pid && !shutdown_signal) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                if (now.tv_sec - launchd_started.tv_sec < 1) {
                    sleep(1);
                }
                clock_gettime(CLOCK_MONOTONIC, &launchd_started);
                launchd_pid = start_launchd();
            } else if (pid < 0 && errno == ECHILD) {
                pause();
            }
        }
        shut_down(shutdown_signal == SIGTERM ? RB_AUTOBOOT : RB_POWER_OFF);
        return 0;
    }
    detect_window_size();
    struct termios tty_mode;
    bool have_mode = tcgetattr(0, &tty_mode) == 0;
    while (!shutdown_signal) {
        struct timespec started;
        clock_gettime(CLOCK_MONOTONIC, &started);
        pid_t session = start_session(have_mode ? &tty_mode : NULL);
        while (!shutdown_signal) {
            pid_t pid = waitpid(-1, NULL, 0);
            if (pid == launchd_pid && !shutdown_signal) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                if (now.tv_sec - launchd_started.tv_sec < 1) {
                    sleep(1);
                }
                clock_gettime(CLOCK_MONOTONIC, &launchd_started);
                launchd_pid = start_launchd();
                continue;
            }
            if (pid == session || (pid < 0 && errno == ECHILD)) {
                break;
            }
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (!shutdown_signal && now.tv_sec - started.tv_sec < 1) {
            sleep(1); // Don't spin if sessions fail at once
        }
    }
    if (shutdown_signal) {
        shut_down(shutdown_signal == SIGTERM ? RB_AUTOBOOT : RB_POWER_OFF);
    }
    return 0; // The kernel powers off once init exits
}
