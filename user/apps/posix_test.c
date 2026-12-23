// FILE: user/apps/posix_test.c
// Verification for fork, execve, pipe+dup2, fcntl(F_DUPFD/FD_CLOEXEC), termios, setpgid, poll

#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

int main(void)
{
    // 1. Verify termios + winsize on /dev/tty
    int tty = open("/dev/tty", O_RDWR);
    if (tty < 0) {
        printf("[TEST] posix: FAIL (open /dev/tty)\n");
        return 1;
    }
    struct termios tio;
    if (tcgetattr(tty, &tio) != 0 || !(tio.c_lflag & ICANON)) {
        printf("[TEST] posix: FAIL (tcgetattr)\n");
        return 1;
    }
    struct winsize ws;
    if (ioctl(tty, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0) {
        printf("[TEST] posix: FAIL (TIOCGWINSZ)\n");
        return 1;
    }
    close(tty);

    // 2. Verify fcntl F_DUPFD_CLOEXEC + F_GETFD
    int pfd[2];
    if (pipe(pfd) != 0) {
        printf("[TEST] posix: FAIL (pipe)\n");
        return 1;
    }
    int dupfd = fcntl(pfd[0], F_DUPFD_CLOEXEC, 10);
    if (dupfd < 10 || (fcntl(dupfd, F_GETFD) & FD_CLOEXEC) == 0) {
        printf("[TEST] posix: FAIL (F_DUPFD_CLOEXEC=%d)\n", dupfd);
        return 1;
    }
    close(dupfd);

    // 3. Verify fork + pipe + execve (/bin/calc 21 + 21) + waitpid + poll
    pid_t pid = fork();
    if (pid < 0) {
        printf("[TEST] posix: FAIL (fork)\n");
        return 1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char *argv[] = {"/usr/vos/bin/calc", "21", "+", "21", NULL};
        char *envp[] = {"PATH=/usr/vos/bin:/bin", NULL};
        execve("/usr/vos/bin/calc", argv, envp);
        _exit(127);
    }

    close(pfd[1]);
    struct pollfd pf = {.fd = pfd[0], .events = POLLIN, .revents = 0};
    if (poll(&pf, 1, 2000) <= 0 || !(pf.revents & POLLIN)) {
        printf("[TEST] posix: FAIL (poll)\n");
        return 1;
    }

    char buf[32];
    ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
    close(pfd[0]);
    if (n <= 0) {
        printf("[TEST] posix: FAIL (read pipe)\n");
        return 1;
    }
    buf[n] = '\0';

    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("[TEST] posix: FAIL (waitpid status=0x%x)\n", status);
        return 1;
    }
    if (strncmp(buf, "42", 2) != 0) {
        printf("[TEST] posix: FAIL (pipe got='%s' expected='42')\n", buf);
        return 1;
    }

    printf("[POSIX] tty=%ux%u fork+execve+pipe+poll=42\n", ws.ws_col, ws.ws_row);
    printf("[TEST] posix: PASS\n");
    return 0;
}
