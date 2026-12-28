// FILE: user/apps/vsound.c
// CLI client for the vsoundd interface sound service (Phase 30 F2).
// Usage:
//   vsound play <NAME>
//   vsound list
//   vsound status

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCK_PATH  "/run/vsound.sock"
#define SOUNDS_DIR "/usr/share/vos/sounds"

static bool valid_sound_name(const char *name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len > 60 || strstr(name, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }
    return true;
}

static int connect_vsoundd(void)
{
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int cmd_play(const char *name)
{
    if (!valid_sound_name(name)) {
        fprintf(stderr, "vsound: invalid sound name '%s'\n", name ? name : "");
        return 2;
    }
    int fd = connect_vsoundd();
    if (fd < 0) {
        fprintf(stderr, "vsound: vsoundd is not running (%s)\n", SOCK_PATH);
        return 1;
    }
    char msg[96];
    int n = snprintf(msg, sizeof(msg), "play %s", name);
    if (n > 0) {
        (void)send(fd, msg, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
    close(fd);
    return 0;
}

static int cmd_list(void)
{
    DIR *d = opendir(SOUNDS_DIR);
    if (!d) {
        perror(SOUNDS_DIR);
        return 1;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        size_t len = strlen(de->d_name);
        if (len > 4 && strcmp(de->d_name + len - 4, ".wav") == 0) {
            printf("%.*s\n", (int)(len - 4), de->d_name);
        }
    }
    closedir(d);
    return 0;
}

static int cmd_status(void)
{
    int fd = connect_vsoundd();
    if (fd >= 0) {
        close(fd);
        printf("running\n");
        return 0;
    }
    printf("stopped\n");
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vsound play <NAME> | list | status\n");
        return 2;
    }
    if (strcmp(argv[1], "play") == 0 && argc >= 3) {
        return cmd_play(argv[2]);
    }
    if (strcmp(argv[1], "list") == 0) {
        return cmd_list();
    }
    if (strcmp(argv[1], "status") == 0) {
        return cmd_status();
    }
    fprintf(stderr, "usage: vsound play <NAME> | list | status\n");
    return 2;
}
