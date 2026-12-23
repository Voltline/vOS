// FILE: user/apps/init.c
// /sbin/init: sets up the system, runs a login shell on the console, and reaps orphans.
// Leaving the shell shuts the system down. SIGTERM reboots, SIGUSR1 and SIGUSR2 power off
// (the convention of BusyBox `reboot`, `halt`, and `poweroff`).

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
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
    reboot(how);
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

static pid_t start_login_shell(void)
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
    detect_window_size();
    pid_t shell = start_login_shell();
    while (!shutdown_signal) {
        pid_t pid = waitpid(-1, NULL, 0);
        if (pid == shell || (pid < 0 && errno == ECHILD)) {
            break;
        }
    }
    if (shutdown_signal) {
        shut_down(shutdown_signal == SIGTERM ? RB_AUTOBOOT : RB_POWER_OFF);
    }
    return 0; // The kernel powers off once init exits
}
