// FILE: user/apps/posix/write.c
// write: write to another user (POSIX)
//
// usage: write user_name [terminal]
// Copies lines from standard input to the terminal of user_name, after a line that says who
// the message is from, and ends with "EOF" at end of input. Without a terminal operand, write
// picks the user's terminal that takes messages (see mesg) and was used most recently; logins
// are found as who finds them, from /proc. Control characters other than tab, bell, and
// backspace are shown as ^X so that a message cannot reprogram the terminal. write is
// set-group-ID to the tty group, which may write to a terminal whose owner allows it.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int out = -1;

static int tty_path(dev_t rdev, char *path, size_t len) {
    static const char *const dirs[] = {"/dev/pts", "/dev", NULL};
    for (int d = 0; dirs[d]; d++) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            if (e->d_name[0] == '.') continue;
            snprintf(path, len, "%s/%s", dirs[d], e->d_name);
            struct stat st;
            if (strcmp(path, "/dev/tty") != 0 && stat(path, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == rdev) {
                closedir(dir);
                return 1;
            }
        }
        closedir(dir);
    }
    return 0;
}

// the terminal of USER's most recently used login that takes messages, into PATH
static int find_terminal(uid_t uid, char *path, size_t len, int *any_login) {
    DIR *proc = opendir("/proc");
    if (!proc) return 0;
    time_t best_time = -1;
    struct dirent *e;
    *any_login = 0;
    while ((e = readdir(proc))) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 0) continue;
        char p[64], buf[1024];
        snprintf(p, sizeof p, "/proc/%ld/stat", pid);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        char *q = strrchr(buf, ')'), state;
        long ppid, pgrp, sid;
        unsigned long long tty;
        if (!q || sscanf(q + 2, "%c %ld %ld %ld %llu", &state, &ppid, &pgrp, &sid, &tty) != 5) continue;
        if (sid != pid || tty == 0 || state == 'Z') continue;
        snprintf(p, sizeof p, "/proc/%ld/status", pid);
        f = fopen(p, "r");
        if (!f) continue;
        uid_t owner = (uid_t)-1;
        while (fgets(buf, sizeof buf, f))
            if (strncmp(buf, "Uid:", 4) == 0) owner = (uid_t)strtoul(buf + 4, NULL, 10);
        fclose(f);
        if (owner != uid) continue;
        char tp[PATH_MAX];
        if (!tty_path((dev_t)tty, tp, sizeof tp)) continue;
        *any_login = 1;
        struct stat st;
        if (stat(tp, &st) != 0 || !(st.st_mode & S_IWGRP)) continue;
        time_t used = st.st_atime > st.st_mtime ? st.st_atime : st.st_mtime;
        if (used > best_time) {
            best_time = used;
            snprintf(path, len, "%s", tp);
        }
    }
    closedir(proc);
    return best_time >= 0;
}

static void put(const char *s, size_t n) {
    while (n) {
        ssize_t w = write(out, s, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "write: %s\n", strerror(errno));
            exit(1);
        }
        s += w;
        n -= (size_t)w;
    }
}

static void on_signal(int sig) {
    (void)sig;
    put("EOF\r\n", 5);
    _exit(0);
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: write user_name [terminal]\n");
        return 1;
    }
    struct passwd *pw = getpwnam(argv[1]);
    if (!pw) {
        fprintf(stderr, "write: %s: no such user\n", argv[1]);
        return 1;
    }
    char path[PATH_MAX];
    if (argc == 3) {
        const char *t = argv[2];
        if (strncmp(t, "/dev/", 5) == 0) t += 5;
        if (strstr(t, "..")) {
            fprintf(stderr, "write: %s: invalid terminal\n", argv[2]);
            return 1;
        }
        snprintf(path, sizeof path, "/dev/%s", t);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode)) {
            fprintf(stderr, "write: %s: no such terminal\n", argv[2]);
            return 1;
        }
        if (st.st_uid != pw->pw_uid) {
            fprintf(stderr, "write: %s is not logged in on %s\n", argv[1], argv[2]);
            return 1;
        }
        if (!(st.st_mode & S_IWGRP) && getuid() != 0) {
            fprintf(stderr, "write: %s has messages turned off on %s\n", argv[1], argv[2]);
            return 1;
        }
    } else {
        int any;
        if (!find_terminal(pw->pw_uid, path, sizeof path, &any)) {
            if (any) fprintf(stderr, "write: %s has messages turned off\n", argv[1]);
            else fprintf(stderr, "write: %s is not logged in\n", argv[1]);
            return 1;
        }
    }
    out = open(path, O_WRONLY | O_NOCTTY);
    // only the terminal needed the tty group
    if (setgid(getgid()) != 0) return 1;
    if (out < 0) {
        fprintf(stderr, "write: %s: %s\n", path, strerror(errno));
        return 1;
    }
    struct passwd *me = getpwuid(getuid());
    const char *myname = me ? me->pw_name : "?";
    const char *mytty = ttyname(0);
    if (!mytty) mytty = ttyname(2);
    if (mytty && strncmp(mytty, "/dev/", 5) == 0) mytty += 5;
    char head[512], when[32];
    time_t now = time(NULL);
    strftime(when, sizeof when, "%H:%M", localtime(&now));
    char host[256] = "";
    gethostname(host, sizeof host - 1);
    int n = snprintf(head, sizeof head, "\r\n\aMessage from %s@%s on %s at %s ...\r\n", myname, host,
                     mytty ? mytty : "(no terminal)", when);
    put(head, (size_t)n);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGTERM, on_signal);
    int c;
    char buf[8];
    while ((c = getchar()) != EOF) {
        size_t len = 0;
        if (c == '\n') {
            buf[len++] = '\r';
            buf[len++] = '\n';
        } else if (c == '\t' || c == '\a' || c == '\b' || (c >= 0x20 && c != 0x7f) || c >= 0x80) {
            buf[len++] = (char)c;
        } else {
            buf[len++] = '^';
            buf[len++] = (char)(c == 0x7f ? '?' : c + '@');
        }
        put(buf, len);
    }
    put("EOF\r\n", 5);
    return 0;
}
