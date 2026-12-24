// FILE: user/apps/test_init.c
// /sbin/init of the bring-up image for a new architecture: runs the C test programs one after
// another, reports each, and exits (the kernel then powers off). Arguments name the tests to run.

#define _GNU_SOURCE

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *const tests[][3] = {
    {"musl_test", "alpha", "beta"},
    {"posix_test"},
    {"smp_test"},
    {"kernel_test"},
    {"mm_test"},
    {"fs_test"},
    {"timer_test"},
    {"unix_test"},
    {"pty_test"},
};

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char *env[] = {"PATH=/usr/vos/bin:/bin", "HOME=/root", "TERM=vt100", "TEST_VAR=vos-env-ok", NULL};
    int passed = 0, ran = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
        char path[64];
        snprintf(path, sizeof(path), "/usr/vos/bin/%s", tests[i][0]);
        char *argv[4] = {(char *)tests[i][0], (char *)tests[i][1], (char *)tests[i][2], NULL};
        printf("[TESTINIT] running %s\n", tests[i][0]);
        pid_t pid = fork();
        if (pid == 0) {
            setsid(); // Each test is a session led by itself, on the console as its terminal
            ioctl(0, TIOCSCTTY, 0);
            (void)!chdir("/tmp");
            execve(path, argv, env);
            _exit(127);
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0) {
        }
        bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        printf("[TESTINIT] %s: %s (status %#x)\n", tests[i][0], ok ? "PASS" : "FAIL", status);
        passed += ok;
        ran++;
    }
    sync();
    printf("[TEST] test_init: %s (%d/%d)\n", passed == ran ? "PASS" : "FAIL", passed, ran);
    return 0;
}
