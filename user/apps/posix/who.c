// FILE: user/apps/posix/who.c
// who: display who is on the system (POSIX)
//
// usage: who [-mTu] [-abdHlprt] [am i]
//        who -q
// vOS keeps no utmp file, so who builds its list from /proc: a login is a session whose leader
// has a controlling terminal, and the user is the owner of that leader. Each line gives the
// user's name, the terminal, and the time the session began. -T adds whether the terminal
// takes messages (+ when its group may write to it, - when not), -u the time since the terminal
// was last used ('.' within the last minute, "old" past a day) and the leader's process ID, -H
// a heading, -m (or "am i") only the terminal of standard input, -q only the names and their
// number, -b the time of the last boot, and -a all of these. -d, -l, -p, -r, and -t select
// dead processes, login prompts, other processes started by init, the run level, and clock
// changes, which vOS does not record, so they show nothing.

#include <dirent.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct login {
    char name[64];
    char line[64];
    time_t start;
    int pid;
    dev_t rdev;
};

static time_t boot_time(void) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return 0;
    char buf[256];
    time_t t = 0;
    while (fgets(buf, sizeof buf, f))
        if (strncmp(buf, "btime ", 6) == 0) t = (time_t)strtoll(buf + 6, NULL, 10);
    fclose(f);
    return t;
}

// the name of the terminal device RDEV under /dev, without "/dev/"
static int tty_name(dev_t rdev, char *out, size_t len) {
    static const char *const dirs[] = {"/dev/pts", "/dev", NULL};
    for (int d = 0; dirs[d]; d++) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            if (e->d_name[0] == '.') continue;
            char path[PATH_MAX];
            snprintf(path, sizeof path, "%s/%s", dirs[d], e->d_name);
            struct stat st;
            if (stat(path, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == rdev) {
                // /dev/tty and /dev/console stand for other terminals
                if (strcmp(path, "/dev/tty") == 0) continue;
                snprintf(out, len, "%s", path + 5);
                closedir(dir);
                return 1;
            }
        }
        closedir(dir);
    }
    return 0;
}

static int read_logins(struct login **out) {
    DIR *proc = opendir("/proc");
    if (!proc) return -1;
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    time_t boot = boot_time();
    struct login *v = NULL;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(proc))) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 0) continue;
        char path[64], buf[1024];
        snprintf(path, sizeof path, "/proc/%ld/stat", pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        size_t len = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[len] = 0;
        char *p = strrchr(buf, ')');
        if (!p) continue;
        // state ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt utime stime
        // cutime cstime priority nice num_threads itrealvalue starttime
        char state;
        long ppid, pgrp, sid, tpgid;
        unsigned long long tty, start = 0;
        if (sscanf(p + 2, "%c %ld %ld %ld %llu %ld", &state, &ppid, &pgrp, &sid, &tty, &tpgid) != 6) continue;
        if (sid != pid || tty == 0 || state == 'Z') continue;
        int field = 0;
        for (char *q = p + 2; *q; q++) {
            if (*q == ' ' && ++field == 19) {
                start = strtoull(q + 1, NULL, 10);
                break;
            }
        }
        struct stat st;
        snprintf(path, sizeof path, "/proc/%ld", pid);
        if (stat(path, &st) != 0) continue;
        // the real user from status, which follows setuid() where the directory owner may not
        snprintf(path, sizeof path, "/proc/%ld/status", pid);
        uid_t uid = st.st_uid;
        f = fopen(path, "r");
        if (f) {
            while (fgets(buf, sizeof buf, f))
                if (strncmp(buf, "Uid:", 4) == 0) uid = (uid_t)strtoul(buf + 4, NULL, 10);
            fclose(f);
        }
        v = realloc(v, (size_t)(n + 1) * sizeof *v);
        if (!v) return -1;
        struct login *l = &v[n++];
        memset(l, 0, sizeof *l);
        struct passwd *pw = getpwuid(uid);
        if (pw) snprintf(l->name, sizeof l->name, "%s", pw->pw_name);
        else snprintf(l->name, sizeof l->name, "%u", (unsigned)uid);
        l->rdev = (dev_t)tty;
        if (!tty_name((dev_t)tty, l->line, sizeof l->line))
            snprintf(l->line, sizeof l->line, "tty%llu", tty);
        l->start = boot + (time_t)(start / (unsigned long long)hz);
        l->pid = (int)pid;
    }
    closedir(proc);
    *out = v;
    return n;
}

static int cmp_login(const void *a, const void *b) {
    const struct login *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start ? 1 : x->pid - y->pid;
}

static void fmt_time(time_t t, char *buf, size_t len) {
    struct tm *tm = localtime(&t);
    strftime(buf, len, "%b %e %H:%M", tm);
}

int main(int argc, char **argv) {
    int a = 0, b = 0, H = 0, m = 0, q = 0, T = 0, u = 0, other = 0, opt;
    while ((opt = getopt(argc, argv, "abdHlmpqrstTu")) != -1) {
        switch (opt) {
        case 'a': a = 1; break;
        case 'b': b = 1; break;
        case 'H': H = 1; break;
        case 'm': m = 1; break;
        case 'q': q = 1; break;
        case 'T': T = 1; break;
        case 'u': u = 1; break;
        case 's': break;
        case 'd':
        case 'l':
        case 'p':
        case 'r':
        case 't': other = 1; break;
        default:
            fprintf(stderr, "usage: who [-mTu] [-abdHlprt] [am i]\n       who -q\n");
            return 1;
        }
    }
    int args = argc - optind;
    if (args == 2) m = 1;
    else if (args == 1) {
        fprintf(stderr, "who: %s: vOS keeps no utmp file; the list comes from /proc\n", argv[optind]);
        return 1;
    } else if (args > 2) {
        fprintf(stderr, "usage: who [-mTu] [-abdHlprt] [am i]\n       who -q\n");
        return 1;
    }
    if (a) b = T = u = 1;
    struct login *logins = NULL;
    int n = read_logins(&logins);
    if (n < 0) {
        perror("who: /proc");
        return 1;
    }
    qsort(logins, (size_t)n, sizeof *logins, cmp_login);
    if (q) {
        int count = 0;
        for (int i = 0; i < n; i++) {
            printf("%s%s", count ? " " : "", logins[i].name);
            count++;
        }
        printf("\n# users=%d\n", count);
        return fflush(stdout) ? 1 : 0;
    }
    dev_t mine = 0;
    if (m) {
        struct stat st;
        if (fstat(0, &st) != 0 || !S_ISCHR(st.st_mode)) return 0;
        mine = st.st_rdev;
    }
    if (H) {
        printf("%-8s %s%-12s %-12s", "NAME", T ? "S " : "", "LINE", "TIME");
        if (u) printf(" %-6s %s", "IDLE", "PID");
        printf("\n");
    }
    char tbuf[64];
    if (b && !m) {
        time_t bt = boot_time();
        fmt_time(bt, tbuf, sizeof tbuf);
        printf("%-8s %s%-12s %s\n", "", T ? "  " : "", "system boot", tbuf);
    }
    (void)other;
    time_t now = time(NULL);
    for (int i = 0; i < n; i++) {
        struct login *l = &logins[i];
        if (m && l->rdev != mine) continue;
        char state = '?';
        char path[80];
        snprintf(path, sizeof path, "/dev/%s", l->line);
        struct stat st;
        int have = stat(path, &st) == 0;
        if (have) state = st.st_mode & S_IWGRP ? '+' : '-';
        fmt_time(l->start, tbuf, sizeof tbuf);
        printf("%-8s ", l->name);
        if (T) printf("%c ", state);
        printf("%-12s %-12s", l->line, tbuf);
        if (u) {
            char idle[16] = "  ?";
            if (have) {
                time_t used = st.st_atime > st.st_mtime ? st.st_atime : st.st_mtime;
                long secs = (long)(now - used);
                if (secs < 60) snprintf(idle, sizeof idle, "  .");
                else if (secs >= 24 * 3600) snprintf(idle, sizeof idle, " old");
                else snprintf(idle, sizeof idle, "%02ld:%02ld", secs / 3600, secs / 60 % 60);
            }
            printf(" %-6s %d", idle, l->pid);
        }
        printf("\n");
    }
    return fflush(stdout) ? 1 : 0;
}
