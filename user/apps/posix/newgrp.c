// FILE: user/apps/posix/newgrp.c
// newgrp: change to a new group (POSIX)
//
// usage: newgrp [-l] [group]
// Starts a new shell (the user's from /etc/passwd) whose real and effective group ID is the
// group, named or numbered, after adding it to the supplementary groups; without a group, the
// login group from /etc/passwd. A user who is not a member must give the group's password from
// /etc/gshadow (or /etc/group), and a group without one admits only its members; root may
// change to any group. -l (or a lone "-") starts the shell as a login shell, with a clean
// environment. newgrp is set-user-ID root, and drops that before the shell starts.

#include <crypt.h>
#include <errno.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int is_member(const struct group *g, const char *user, gid_t login_gid) {
    if (g->gr_gid == login_gid) return 1;
    for (char **m = g->gr_mem; m && *m; m++)
        if (strcmp(*m, user) == 0) return 1;
    return 0;
}

// the group's password hash from /etc/gshadow, or from /etc/group
static const char *group_password(const struct group *g) {
    static char hash[512];
    FILE *f = fopen("/etc/gshadow", "r");
    if (f) {
        char line[1024];
        size_t nl = strlen(g->gr_name);
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, g->gr_name, nl) == 0 && line[nl] == ':') {
                char *p = line + nl + 1, *e = strchr(p, ':');
                if (e) *e = 0;
                snprintf(hash, sizeof hash, "%s", p);
                fclose(f);
                return hash;
            }
        }
        fclose(f);
    }
    return g->gr_passwd ? g->gr_passwd : "";
}

static char *ask_password(void) {
    static char buf[256];
    FILE *tty = fopen("/dev/tty", "r+");
    FILE *in = tty ? tty : stdin;
    struct termios old, quiet;
    int have = tcgetattr(fileno(in), &old) == 0;
    fputs("Password: ", tty ? tty : stderr);
    fflush(tty ? tty : stderr);
    if (have) {
        quiet = old;
        quiet.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
        tcsetattr(fileno(in), TCSAFLUSH, &quiet);
    }
    char *r = fgets(buf, sizeof buf, in);
    if (have) tcsetattr(fileno(in), TCSAFLUSH, &old);
    fputc('\n', tty ? tty : stderr);
    if (tty) fclose(tty);
    if (!r) return NULL;
    buf[strcspn(buf, "\n")] = 0;
    return buf;
}

int main(int argc, char **argv) {
    int login = 0, i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "-") == 0) login = 1;
        else if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "usage: newgrp [-l] [group]\n");
            return 1;
        } else {
            break;
        }
    }
    if (argc - i > 1) {
        fprintf(stderr, "usage: newgrp [-l] [group]\n");
        return 1;
    }
    uid_t uid = getuid();
    struct passwd *pw = getpwuid(uid);
    if (!pw) {
        fprintf(stderr, "newgrp: who are you?\n");
        return 1;
    }
    char *user = strdup(pw->pw_name), *shell = strdup(pw->pw_shell && *pw->pw_shell ? pw->pw_shell : "/bin/sh");
    char *home = strdup(pw->pw_dir ? pw->pw_dir : "/");
    gid_t login_gid = pw->pw_gid, gid = login_gid;
    if (i < argc) {
        struct group *g = getgrnam(argv[i]);
        if (!g) {
            char *end;
            unsigned long n = strtoul(argv[i], &end, 10);
            if (!*end && end != argv[i]) g = getgrgid((gid_t)n);
        }
        if (!g) {
            fprintf(stderr, "newgrp: %s: no such group\n", argv[i]);
            return 1;
        }
        gid = g->gr_gid;
        if (uid != 0 && !is_member(g, user, login_gid)) {
            const char *hash = group_password(g);
            if (!*hash || strcmp(hash, "x") == 0 || hash[0] == '!' || hash[0] == '*') {
                fprintf(stderr, "newgrp: permission denied\n");
                return 1;
            }
            char *pass = ask_password();
            const char *c = pass ? crypt(pass, hash) : NULL;
            if (pass) memset(pass, 0, strlen(pass));
            if (!c || strcmp(c, hash) != 0) {
                fprintf(stderr, "newgrp: incorrect password\n");
                return 1;
            }
        }
    }
    // the supplementary groups, with the new one added
    gid_t groups[NGROUPS_MAX + 1];
    int n = getgroups(NGROUPS_MAX, groups);
    if (n < 0) n = 0;
    int present = 0;
    for (int k = 0; k < n; k++) present |= groups[k] == gid;
    if (!present && n < NGROUPS_MAX) groups[n++] = gid;
    if (setgroups((size_t)n, groups) != 0 && geteuid() == 0) {
        fprintf(stderr, "newgrp: setgroups: %s\n", strerror(errno));
        return 1;
    }
    if (setgid(gid) != 0 || setuid(uid) != 0) {
        fprintf(stderr, "newgrp: %s\n", strerror(errno));
        return 1;
    }
    const char *base = strrchr(shell, '/') ? strrchr(shell, '/') + 1 : shell;
    char arg0[PATH_MAX];
    if (login) {
        const char *term = getenv("TERM");
        char *t = term ? strdup(term) : NULL;
        clearenv();
        setenv("HOME", home, 1);
        setenv("SHELL", shell, 1);
        setenv("USER", user, 1);
        setenv("LOGNAME", user, 1);
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
        if (t) setenv("TERM", t, 1);
        if (chdir(home) != 0) chdir("/");
        snprintf(arg0, sizeof arg0, "-%s", base);
    } else {
        snprintf(arg0, sizeof arg0, "%s", base);
    }
    execl(shell, arg0, (char *)NULL);
    fprintf(stderr, "newgrp: %s: %s\n", shell, strerror(errno));
    return 1;
}
