// FILE: user/apps/vsound_test.c
// Smoke test for the vsoundd interface sound service and vsound CLI (Phase 30 F2).

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SOCK_PATH "/run/vsound.sock"

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int run_cmd(const char *const argv[])
{
    pid_t pid = fork();
    if (pid == 0) {
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

int main(void)
{
    // Wait up to 3s for launchd to start vsoundd.
    const char *status_argv[] = {"/usr/bin/vsound", "status", NULL};
    int ok = 0;
    for (int i = 0; i < 30; i++) {
        if (run_cmd(status_argv) == 0) {
            ok = 1;
            break;
        }
        usleep(100000);
    }
    if (!ok) {
        fprintf(stderr, "vsound_test: vsoundd not running\n");
        return 1;
    }

    struct stat st;
    if (stat(SOCK_PATH, &st) != 0 || (st.st_mode & 0777) != 0666) {
        fprintf(stderr, "vsound_test: bad socket mode on %s\n", SOCK_PATH);
        return 1;
    }

    // Non-blocking play must return quickly (< 500 ms).
    const char *play_alert[] = {"/usr/bin/vsound", "play", "alert", NULL};
    long t0 = now_ms();
    if (run_cmd(play_alert) != 0) {
        fprintf(stderr, "vsound_test: vsound play alert failed\n");
        return 1;
    }
    long dt = now_ms() - t0;
    if (dt >= 500) {
        fprintf(stderr, "vsound_test: vsound play alert blocked for %ld ms\n", dt);
        return 1;
    }

    // Concurrent overlapping requests should mix without error.
    const char *play_login[] = {"/usr/bin/vsound", "play", "login", NULL};
    const char *play_pop[] = {"/usr/bin/vsound", "play", "pop", NULL};
    if (run_cmd(play_login) != 0 || run_cmd(play_pop) != 0) {
        fprintf(stderr, "vsound_test: overlapping vsound play failed\n");
        return 1;
    }

    // Wait for mixing/drain to finish, then confirm /dev/dsp is released.
    usleep(800000);
    int dsp = -1;
    for (int i = 0; i < 20; i++) {
        dsp = open("/dev/dsp", O_WRONLY | O_CLOEXEC);
        if (dsp >= 0) {
            break;
        }
        usleep(100000);
    }
    if (dsp < 0) {
        fprintf(stderr, "vsound_test: /dev/dsp still busy after idle: %s\n", strerror(errno));
        return 1;
    }
    close(dsp);

    // Reject path traversal sound names.
    const char *play_bad[] = {"/usr/bin/vsound", "play", "../alert", NULL};
    if (run_cmd(play_bad) == 0) {
        fprintf(stderr, "vsound_test: expected invalid name rejection\n");
        return 1;
    }

    printf("[TEST] vsound_test: PASS (play=%ldms)\n", dt);
    return 0;
}
