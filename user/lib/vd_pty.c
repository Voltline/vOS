// FILE: user/lib/vd_pty.c
// Starting a program on a new pseudo-terminal, for terminal emulators such as vterm.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <vos_display.h>

int vd_pty_resize(int master, int rows, int cols)
{
    struct winsize ws = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols};
    return ioctl(master, TIOCSWINSZ, &ws);
}

int vd_pty_spawn(const char *program, int rows, int cols, int *pid)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0) {
        return -1;
    }
    char *name = ptsname(master);
    if (grantpt(master) != 0 || unlockpt(master) != 0 || !name || vd_pty_resize(master, rows, cols) != 0) {
        int saved = errno;
        close(master);
        errno = saved;
        return -1;
    }
    char slave_path[64];
    strncpy(slave_path, name, sizeof(slave_path) - 1);
    slave_path[sizeof(slave_path) - 1] = 0;

    // The user's shell: $SHELL, else the passwd entry, else /bin/sh
    const char *shell = getenv("SHELL");
    struct passwd *pw = getpwuid(getuid());
    if ((!shell || !*shell) && pw && pw->pw_shell && *pw->pw_shell) {
        shell = pw->pw_shell;
    }
    if (!shell || !*shell) {
        shell = "/bin/sh";
    }

    pid_t child = fork();
    if (child < 0) {
        int saved = errno;
        close(master);
        errno = saved;
        return -1;
    }
    if (child == 0) {
        setsid();
        int slave = open(slave_path, O_RDWR);
        if (slave < 0) {
            _exit(127);
        }
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        if (slave > 2) {
            close(slave);
        }
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        unsetenv("LINES");
        unsetenv("COLUMNS");
        if (pw && !getenv("HOME")) {
            setenv("HOME", pw->pw_dir, 1);
        }
        if (program && *program) {
            execl("/bin/sh", "sh", "-c", program, (char *)NULL);
        } else {
            const char *base = strrchr(shell, '/');
            execl(shell, base ? base + 1 : shell, (char *)NULL);
        }
        _exit(127);
    }
    fcntl(master, F_SETFL, fcntl(master, F_GETFL) | O_NONBLOCK);
    *pid = child;
    return master;
}
