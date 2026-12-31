// FILE: user/apps/posix/at.c
// at, batch, atd: execute commands at a later time (POSIX at and batch)
//
// usage: at [-m] [-f file] [-q queuename] -t time_arg
//        at [-m] [-f file] [-q queuename] timespec...
//        at -r at_job_id...
//        at -l [-q queuename] [at_job_id...]
//        batch [-m] [-f file] [-q queuename]
//        atd
// at reads commands (from standard input, or -f's file) and saves them as a job in
// /var/spool/at, with the environment, the working directory, and the umask of the moment;
// atd, which launchd keeps running, runs each job at its time with /bin/sh as the user who
// submitted it. Jobs in queue "a" (at's default) run at their time; jobs in "b" (batch's) and
// later queues run as soon as the load average falls below 1.5, one at a time. What a job
// writes, and with -m a note even when it writes nothing, is appended to the user's mailbox,
// /var/mail/user. -l lists jobs (root sees everyone's), -r removes them.
//
// A timespec is a time (HHMM, HH:MM, H am/pm, noon, midnight, now, optionally followed by
// "utc"), an optional date (month name and day with an optional year, a weekday, today, or
// tomorrow), and an optional increment ("+ 3 hours", "next week"). A time that has passed
// today means tomorrow. -t takes [[CC]YY]MMDDhhmm[.SS] as touch does. Users in /etc/at.allow
// may use at; without that file, everyone but the users in /etc/at.deny; without either, only
// root. at is set-user-ID root so that it can write the spool directory.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SPOOL "/var/spool/at"
#define SEQFILE SPOOL "/.SEQ"

extern char **environ;

static void die(const char *fmt, const char *arg) {
    fprintf(stderr, "at: ");
    fprintf(stderr, fmt, arg);
    fputc('\n', stderr);
    exit(1);
}

// ---- permission ----

static int listed(const char *file, const char *user, int *exists) {
    FILE *f = fopen(file, "r");
    *exists = f != NULL;
    if (!f) return 0;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, " \t\r\n")] = 0;
        if (strcmp(line, user) == 0) found = 1;
    }
    fclose(f);
    return found;
}

static int allowed(uid_t uid, const char *user) {
    if (uid == 0) return 1;
    int exists;
    int in_allow = listed("/etc/at.allow", user, &exists);
    if (exists) return in_allow;
    int in_deny = listed("/etc/at.deny", user, &exists);
    if (exists) return !in_deny;
    return 0;
}

// ---- parsing times ----

static const char *const months[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                     "jul", "aug", "sep", "oct", "nov", "dec"};
static const char *const wdays[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};

// split the timespec words into tokens: numbers, words, and the signs + : ,
static char **tokens;
static int ntokens, tpos;

static void tokenize(char **words, int n) {
    for (int w = 0; w < n; w++) {
        const char *p = words[w];
        while (*p) {
            if (isspace((unsigned char)*p)) {
                p++;
                continue;
            }
            const char *s = p;
            if (isdigit((unsigned char)*p)) while (isdigit((unsigned char)*p)) p++;
            else if (isalpha((unsigned char)*p)) while (isalpha((unsigned char)*p)) p++;
            else p++;
            tokens = realloc(tokens, (size_t)(ntokens + 1) * sizeof *tokens);
            tokens[ntokens] = strndup(s, (size_t)(p - s));
            for (char *c = tokens[ntokens]; *c; c++) *c = (char)tolower((unsigned char)*c);
            ntokens++;
        }
    }
}

static const char *peek(void) { return tpos < ntokens ? tokens[tpos] : ""; }
static const char *take(void) { return tpos < ntokens ? tokens[tpos++] : ""; }
static int is_num(const char *s) { return *s && isdigit((unsigned char)*s); }

static int prefix_match(const char *word, const char *const *list, int n) {
    if (strlen(word) < 3) return -1;
    for (int i = 0; i < n; i++)
        if (strncmp(word, list[i], 3) == 0) return i;
    return -1;
}

static void bad_time(void) {
    fprintf(stderr, "at: invalid time specification\n");
    exit(1);
}

static time_t parse_timespec(char **words, int n) {
    tokenize(words, n);
    time_t now = time(NULL);
    struct tm tm = *localtime(&now);
    tm.tm_sec = 0;
    int have_time = 1, utc = 0, have_date = 0;
    const char *t = take();
    if (strcmp(t, "now") == 0) {
        have_time = 0;
    } else if (strcmp(t, "noon") == 0) {
        tm.tm_hour = 12;
        tm.tm_min = 0;
    } else if (strcmp(t, "midnight") == 0) {
        tm.tm_hour = 0;
        tm.tm_min = 0;
    } else if (is_num(t)) {
        int hour, min = 0;
        if (strlen(t) > 2 && strcmp(peek(), ":") != 0) {
            if (strlen(t) > 4) bad_time();
            int v = atoi(t);
            hour = v / 100;
            min = v % 100;
        } else {
            hour = atoi(t);
            if (strcmp(peek(), ":") == 0) {
                take();
                const char *m = take();
                if (!is_num(m) || strlen(m) != 2) bad_time();
                min = atoi(m);
            }
        }
        if (strcmp(peek(), "am") == 0 || strcmp(peek(), "pm") == 0) {
            int pm = strcmp(take(), "pm") == 0;
            if (hour < 1 || hour > 12) bad_time();
            hour = hour % 12 + (pm ? 12 : 0);
        }
        if (hour > 23 || min > 59) bad_time();
        tm.tm_hour = hour;
        tm.tm_min = min;
    } else {
        bad_time();
    }
    if (strcmp(peek(), "utc") == 0 || strcmp(peek(), "zulu") == 0) {
        take();
        utc = 1;
    }
    // the date
    const char *d = peek();
    int mon = prefix_match(d, months, 12), wday = prefix_match(d, wdays, 7);
    if (mon >= 0 && isalpha((unsigned char)*d)) {
        take();
        const char *day = take();
        if (!is_num(day)) bad_time();
        tm.tm_mon = mon;
        tm.tm_mday = atoi(day);
        if (strcmp(peek(), ",") == 0) take();
        if (is_num(peek()) && strlen(peek()) == 4) tm.tm_year = atoi(take()) - 1900;
        have_date = 1;
    } else if (wday >= 0) {
        take();
        int add = (wday - tm.tm_wday + 7) % 7;
        tm.tm_mday += add;
        have_date = 2; // a weekday that is today and already past means next week
    } else if (strcmp(d, "today") == 0) {
        take();
        have_date = 3;
    } else if (strcmp(d, "tomorrow") == 0) {
        take();
        tm.tm_mday++;
        have_date = 3;
    }
    // the increment
    long inc = 0;
    const char *unit = NULL;
    if (strcmp(peek(), "+") == 0) {
        take();
        const char *v = take();
        if (!is_num(v)) bad_time();
        inc = atol(v);
        unit = take();
    } else if (strcmp(peek(), "next") == 0) {
        take();
        inc = 1;
        unit = take();
    }
    if (tpos != ntokens) bad_time();
    time_t when;
    if (utc) {
        // the fields are UTC: mktime in local time, then shift by the offset
        struct tm copy = tm;
        copy.tm_isdst = 0;
        when = timegm(&copy);
    } else {
        tm.tm_isdst = -1;
        when = mktime(&tm);
    }
    if (have_time && when < now - 59) {
        if (!have_date || have_date == 2) {
            tm.tm_mday += have_date == 2 ? 7 : 1;
            tm.tm_isdst = -1;
            when = utc ? timegm(&tm) : mktime(&tm);
        } else if (have_date == 1) {
            tm.tm_year++;
            tm.tm_isdst = -1;
            when = utc ? timegm(&tm) : mktime(&tm);
        }
    }
    if (unit) {
        size_t ul = strlen(unit);
        if (ul > 1 && unit[ul - 1] == 's') ul--;
        struct tm t2 = *localtime(&when);
        if (strncmp(unit, "minute", ul) == 0 && ul >= 3) when += inc * 60;
        else if (strncmp(unit, "hour", ul) == 0 && ul >= 2) when += inc * 3600;
        else if (strncmp(unit, "day", ul) == 0 && ul >= 3) {
            t2.tm_mday += (int)inc;
            t2.tm_isdst = -1;
            when = mktime(&t2);
        } else if (strncmp(unit, "week", ul) == 0 && ul >= 4) {
            t2.tm_mday += (int)inc * 7;
            t2.tm_isdst = -1;
            when = mktime(&t2);
        } else if (strncmp(unit, "month", ul) == 0 && ul >= 3) {
            t2.tm_mon += (int)inc;
            t2.tm_isdst = -1;
            when = mktime(&t2);
        } else if (strncmp(unit, "year", ul) == 0 && ul >= 4) {
            t2.tm_year += (int)inc;
            t2.tm_isdst = -1;
            when = mktime(&t2);
        } else {
            bad_time();
        }
    }
    return when;
}

// [[CC]YY]MMDDhhmm[.SS]
static time_t parse_t(const char *s) {
    time_t now = time(NULL);
    struct tm tm = *localtime(&now);
    char digits[16];
    int sec = 0;
    const char *dot = strchr(s, '.');
    size_t n = dot ? (size_t)(dot - s) : strlen(s);
    if (n != 8 && n != 10 && n != 12) bad_time();
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) bad_time();
    memcpy(digits, s, n);
    digits[n] = 0;
    if (dot) {
        if (strlen(dot + 1) != 2 || !isdigit((unsigned char)dot[1]) || !isdigit((unsigned char)dot[2])) bad_time();
        sec = atoi(dot + 1);
    }
    const char *p = digits;
    if (n == 12) {
        tm.tm_year = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0') - 1900;
        p += 4;
    } else if (n == 10) {
        int yy = (p[0] - '0') * 10 + (p[1] - '0');
        tm.tm_year = yy < 69 ? yy + 100 : yy;
        p += 2;
    }
    tm.tm_mon = (p[0] - '0') * 10 + (p[1] - '0') - 1;
    tm.tm_mday = (p[2] - '0') * 10 + (p[3] - '0');
    tm.tm_hour = (p[4] - '0') * 10 + (p[5] - '0');
    tm.tm_min = (p[6] - '0') * 10 + (p[7] - '0');
    tm.tm_sec = sec;
    tm.tm_isdst = -1;
    if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour > 23 || tm.tm_min > 59 ||
        sec > 60)
        bad_time();
    return mktime(&tm);
}

// ---- the spool ----

struct job {
    long id;
    char queue;
    time_t when;
    char name[NAME_MAX + 1];
    uid_t uid;
    int running;
};

static int parse_name(const char *name, struct job *j) {
    const char *s = name;
    j->running = *s == '=';
    if (j->running) s++;
    char q;
    long long when;
    long id;
    char extra;
    if (sscanf(s, "%ld.%c.%lld%c", &id, &q, &when, &extra) != 3) return 0;
    j->id = id;
    j->queue = q;
    j->when = (time_t)when;
    snprintf(j->name, sizeof j->name, "%s", name);
    return 1;
}

static int read_jobs(struct job **out) {
    DIR *d = opendir(SPOOL);
    if (!d) return -1;
    struct job *v = NULL;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        struct job j;
        if (!parse_name(e->d_name, &j)) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof path, SPOOL "/%s", e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        // the owner is recorded in the job's header line
        j.uid = st.st_uid;
        FILE *f = fopen(path, "r");
        if (f) {
            char line[256];
            for (int k = 0; k < 3 && fgets(line, sizeof line, f); k++) {
                char *u = strstr(line, "# atjob uid=");
                if (u) j.uid = (uid_t)strtoul(u + 12, NULL, 10);
            }
            fclose(f);
        }
        v = realloc(v, (size_t)(n + 1) * sizeof *v);
        v[n++] = j;
    }
    closedir(d);
    *out = v;
    return n;
}

static int cmp_job(const void *a, const void *b) {
    const struct job *x = a, *y = b;
    if (x->when != y->when) return x->when < y->when ? -1 : 1;
    return x->id < y->id ? -1 : x->id > y->id;
}

static long next_id(void) {
    int fd = open(SEQFILE, O_RDWR | O_CREAT, 0600);
    if (fd < 0) die("%s", strerror(errno));
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    fcntl(fd, F_SETLKW, &fl);
    char buf[32] = "";
    ssize_t r = read(fd, buf, sizeof buf - 1);
    long id = r > 0 ? atol(buf) + 1 : 1;
    if (id <= 0) id = 1;
    int len = snprintf(buf, sizeof buf, "%ld\n", id);
    lseek(fd, 0, SEEK_SET);
    if (write(fd, buf, (size_t)len) != len || ftruncate(fd, len) != 0) die("%s", strerror(errno));
    close(fd);
    return id;
}

// a shell word, in single quotes
static void put_quoted(FILE *f, const char *s) {
    fputc('\'', f);
    for (; *s; s++) {
        if (*s == '\'') fputs("'\\''", f);
        else fputc(*s, f);
    }
    fputc('\'', f);
}

static int valid_name(const char *s) {
    if (!isalpha((unsigned char)*s) && *s != '_') return 0;
    for (; *s && *s != '='; s++)
        if (!isalnum((unsigned char)*s) && *s != '_') return 0;
    return *s == '=';
}

static void submit(time_t when, char queue, int mail, const char *file, uid_t uid, const char *user, int quiet_now) {
    FILE *in = stdin;
    if (file) {
        // read the file as the user, not as root
        uid_t eu = geteuid();
        if (seteuid(uid) != 0) die("%s", strerror(errno));
        in = fopen(file, "r");
        int err = errno;
        if (seteuid(eu) != 0) die("%s", strerror(errno));
        if (!in) die("%s", strerror(err));
    }
    if (mkdir("/var/spool", 0755) != 0 && errno != EEXIST) die(SPOOL ": %s", strerror(errno));
    if (mkdir(SPOOL, 0700) != 0 && errno != EEXIST) die(SPOOL ": %s", strerror(errno));
    long id = next_id();
    char path[PATH_MAX], tmp[PATH_MAX];
    snprintf(path, sizeof path, SPOOL "/%ld.%c.%lld", id, queue, (long long)when);
    snprintf(tmp, sizeof tmp, SPOOL "/.new.%ld", id);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) die("%s", strerror(errno));
    FILE *out = fdopen(fd, "w");
    fprintf(out, "#!/bin/sh\n# atjob uid=%u gid=%u user=%s mail=%d\n", (unsigned)uid, (unsigned)getgid(), user, mail);
    mode_t um = umask(0);
    umask(um);
    fprintf(out, "umask %03o\n", (unsigned)um);
    for (char **e = environ; *e; e++) {
        if (!valid_name(*e)) continue;
        size_t nl = (size_t)(strchr(*e, '=') - *e);
        // these describe the terminal or the shell of the moment, not the job's
        static const char *const skip[] = {"TERM", "DISPLAY", "_", "SHLVL", "OLDPWD", "TERMCAP", "COLUMNS", "LINES", NULL};
        int k = 0;
        while (skip[k] && (strlen(skip[k]) != nl || strncmp(skip[k], *e, nl) != 0)) k++;
        if (skip[k]) continue;
        fprintf(out, "%.*s=", (int)nl, *e);
        put_quoted(out, *e + nl + 1);
        fprintf(out, "; export %.*s\n", (int)nl, *e);
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof cwd)) {
        fputs("cd ", out);
        put_quoted(out, cwd);
        fputs(" || { echo 'at: cannot change to the working directory' >&2; exit 1; }\n", out);
    }
    int c, any = 0;
    while ((c = getc(in)) != EOF) {
        fputc(c, out);
        any = 1;
        if (c == '\n') any = 0;
    }
    if (any) fputc('\n', out);
    if (in != stdin) fclose(in);
    if (fchown(fd, uid, getgid()) != 0) {}
    if (fclose(out) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        die("%s", strerror(errno));
    }
    char date[64];
    strftime(date, sizeof date, "%a %b %e %H:%M:%S %Y", localtime(&when));
    if (!quiet_now) fprintf(stderr, "job %ld at %s\n", id, date);
}

// ---- the daemon ----

static double loadavg(void) {
    FILE *f = fopen("/proc/loadavg", "r");
    double v = 0;
    if (f) {
        if (fscanf(f, "%lf", &v) != 1) v = 0;
        fclose(f);
    }
    return v;
}

static void deliver(const struct passwd *pw, long id, const char *outpath, int mail, int status) {
    struct stat st;
    int has_output = stat(outpath, &st) == 0 && st.st_size > 0;
    if (!has_output && !mail) return;
    mkdir("/var/mail", 01777);
    char box[PATH_MAX];
    snprintf(box, sizeof box, "/var/mail/%s", pw->pw_name);
    int fd = open(box, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    struct stat bs;
    if (fstat(fd, &bs) != 0 || !S_ISREG(bs.st_mode)) {
        close(fd);
        return;
    }
    if (bs.st_size == 0 && fchown(fd, pw->pw_uid, pw->pw_gid) != 0) {}
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    fcntl(fd, F_SETLKW, &fl);
    FILE *m = fdopen(fd, "a");
    time_t now = time(NULL);
    char date[64];
    strftime(date, sizeof date, "%a %b %e %H:%M:%S %Y", localtime(&now));
    fprintf(m, "From atd %s\nFrom: atd\nTo: %s\nSubject: Output from your job %ld\n\n", date, pw->pw_name, id);
    if (has_output) {
        FILE *o = fopen(outpath, "r");
        if (o) {
            char buf[4096];
            int last = '\n';
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, o)) > 0) {
                // a line starting with "From " would start a new message in the mailbox
                for (size_t i = 0; i < n; i++) {
                    if (last == '\n' && i + 5 <= n && strncmp(buf + i, "From ", 5) == 0) fputc('>', m);
                    fputc(buf[i], m);
                    last = buf[i];
                }
            }
            if (last != '\n') fputc('\n', m);
            fclose(o);
        }
    } else {
        fprintf(m, "Job %ld finished with no output.\n", id);
    }
    if (WIFEXITED(status) && WEXITSTATUS(status)) fprintf(m, "(exit status %d)\n", WEXITSTATUS(status));
    fputc('\n', m);
    fclose(m);
}

static pid_t run_job(const struct job *j) {
    char path[PATH_MAX], running[PATH_MAX];
    snprintf(path, sizeof path, SPOOL "/%s", j->name);
    snprintf(running, sizeof running, SPOOL "/=%s", j->name);
    if (rename(path, running) != 0) return -1;
    pid_t pid = fork();
    if (pid != 0) return pid;
    // the child: wait for the job, then deliver its output
    setsid();
    int in = open(running, O_RDONLY);
    struct passwd *pw = getpwuid(j->uid);
    int mail = 0;
    gid_t gid = pw ? pw->pw_gid : 65534;
    FILE *f = in >= 0 ? fdopen(dup(in), "r") : NULL;
    if (f) {
        char line[256];
        for (int k = 0; k < 3 && fgets(line, sizeof line, f); k++) {
            char *p = strstr(line, " mail=");
            if (p) mail = atoi(p + 6);
            p = strstr(line, " gid=");
            if (p) gid = (gid_t)strtoul(p + 5, NULL, 10);
        }
        fclose(f);
    }
    if (in < 0 || !pw) {
        unlink(running);
        _exit(1);
    }
    char outpath[PATH_MAX];
    snprintf(outpath, sizeof outpath, SPOOL "/.out.%ld", j->id);
    int out = open(outpath, O_RDWR | O_CREAT | O_TRUNC, 0600);
    pid_t sh = fork();
    if (sh == 0) {
        lseek(in, 0, SEEK_SET);
        dup2(in, 0);
        if (out >= 0) {
            dup2(out, 1);
            dup2(out, 2);
        }
        for (int fd = 3; fd < 256; fd++) close(fd);
        if (initgroups(pw->pw_name, gid) != 0 || setgid(gid) != 0 || setuid(pw->pw_uid) != 0) _exit(127);
        clearenv();
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
        setenv("HOME", pw->pw_dir, 1);
        setenv("LOGNAME", pw->pw_name, 1);
        setenv("USER", pw->pw_name, 1);
        setenv("SHELL", "/bin/sh", 1);
        if (chdir(pw->pw_dir) != 0) chdir("/");
        execl("/bin/sh", "sh", "-s", (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (sh > 0) waitpid(sh, &status, 0);
    close(in);
    if (out >= 0) close(out);
    unlink(running);
    deliver(pw, j->id, outpath, mail, status);
    unlink(outpath);
    _exit(0);
}

static int atd(void) {
    if (getuid() != 0) {
        fprintf(stderr, "atd: must be run by root\n");
        return 1;
    }
    mkdir("/var/spool", 0755);
    mkdir(SPOOL, 0700);
    signal(SIGCHLD, SIG_DFL);
    // jobs left marked as running by a crash are run again
    struct job *jobs;
    int n = read_jobs(&jobs);
    for (int i = 0; i < n; i++) {
        if (!jobs[i].running) continue;
        char from[PATH_MAX], to[PATH_MAX];
        snprintf(from, sizeof from, SPOOL "/%s", jobs[i].name);
        snprintf(to, sizeof to, SPOOL "/%s", jobs[i].name + 1);
        rename(from, to);
    }
    free(jobs);
    pid_t batch_pid = 0;
    for (;;) {
        while (1) {
            int st;
            pid_t p = waitpid(-1, &st, WNOHANG);
            if (p <= 0) break;
            if (p == batch_pid) batch_pid = 0;
        }
        n = read_jobs(&jobs);
        if (n > 0) qsort(jobs, (size_t)n, sizeof *jobs, cmp_job);
        time_t now = time(NULL);
        for (int i = 0; i < n; i++) {
            struct job *j = &jobs[i];
            if (j->running || j->when > now) continue;
            if (j->queue >= 'b' && j->queue <= 'z') {
                if (batch_pid || loadavg() >= 1.5) continue;
                batch_pid = run_job(j);
                if (batch_pid < 0) batch_pid = 0;
            } else {
                run_job(j);
            }
        }
        free(jobs);
        sleep(5);
    }
}

// ---- listing and removing ----

static int list_jobs(uid_t uid, char queue, char **ids, int nids) {
    struct job *jobs;
    int n = read_jobs(&jobs);
    if (n < 0) return 0;
    qsort(jobs, (size_t)n, sizeof *jobs, cmp_job);
    int status = 0;
    for (int i = 0; i < n; i++) {
        struct job *j = &jobs[i];
        if (uid != 0 && j->uid != uid) continue;
        if (queue && j->queue != queue) continue;
        if (nids) {
            int want = 0;
            for (int k = 0; k < nids; k++)
                if (atol(ids[k]) == j->id) want = 1;
            if (!want) continue;
        }
        char date[64];
        strftime(date, sizeof date, "%a %b %e %H:%M:%S %Y", localtime(&j->when));
        struct passwd *pw = getpwuid(j->uid);
        printf("%ld\t%s %c %s%s\n", j->id, date, j->running ? '=' : j->queue, pw ? pw->pw_name : "?",
               j->running ? " (running)" : "");
    }
    free(jobs);
    return status;
}

static int remove_jobs(uid_t uid, char **ids, int nids) {
    struct job *jobs;
    int n = read_jobs(&jobs);
    int status = 0;
    for (int k = 0; k < nids; k++) {
        char *end;
        long id = strtol(ids[k], &end, 10);
        int done = 0;
        for (int i = 0; *end == 0 && i < n; i++) {
            if (jobs[i].id != id) continue;
            done = 1;
            if (uid != 0 && jobs[i].uid != uid) {
                fprintf(stderr, "at: %s: not your job\n", ids[k]);
                status = 1;
            } else {
                char path[PATH_MAX];
                snprintf(path, sizeof path, SPOOL "/%s", jobs[i].name);
                if (unlink(path) != 0) {
                    fprintf(stderr, "at: %s: %s\n", ids[k], strerror(errno));
                    status = 1;
                }
            }
        }
        if (!done) {
            fprintf(stderr, "at: %s: no such job\n", ids[k]);
            status = 1;
        }
    }
    if (n > 0) free(jobs);
    return status;
}

int main(int argc, char **argv) {
    const char *prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    if (strcmp(prog, "atd") == 0) return atd();
    int batch = strcmp(prog, "batch") == 0;
    int mail = 0, list = 0, rm = 0, opt;
    const char *file = NULL, *tflag = NULL;
    char queue = 0;
    while ((opt = getopt(argc, argv, batch ? "mf:q:" : "mf:q:t:lr")) != -1) {
        switch (opt) {
        case 'm': mail = 1; break;
        case 'f': file = optarg; break;
        case 'q':
            if (strlen(optarg) != 1 || !isalpha((unsigned char)optarg[0])) die("invalid queue: %s", optarg);
            queue = optarg[0];
            break;
        case 't': tflag = optarg; break;
        case 'l': list = 1; break;
        case 'r': rm = 1; break;
        default:
            if (batch) fprintf(stderr, "usage: batch [-m] [-f file] [-q queuename]\n");
            else
                fprintf(stderr, "usage: at [-m] [-f file] [-q queuename] -t time_arg\n"
                                "       at [-m] [-f file] [-q queuename] timespec...\n"
                                "       at -r at_job_id...\n"
                                "       at -l [-q queuename] [at_job_id...]\n");
            return 1;
        }
    }
    uid_t uid = getuid();
    struct passwd *pw = getpwuid(uid);
    if (!pw) die("%s", "who are you?");
    char *user = strdup(pw->pw_name);
    if (list) return list_jobs(uid, queue, argv + optind, argc - optind) | (fflush(stdout) ? 1 : 0);
    if (rm) {
        if (optind >= argc) die("%s", "-r needs a job number");
        return remove_jobs(uid, argv + optind, argc - optind);
    }
    if (!allowed(uid, user)) die("%s", "you do not have permission to use at");
    time_t when;
    if (batch) {
        if (optind < argc) die("%s", "batch takes no time");
        when = time(NULL);
        if (!queue) queue = 'b';
    } else if (tflag) {
        if (optind < argc) die("%s", "-t takes no timespec");
        when = parse_t(tflag);
    } else {
        if (optind >= argc) die("%s", "a time is needed");
        when = parse_timespec(argv + optind, argc - optind);
    }
    if (!queue) queue = 'a';
    submit(when, queue, mail, file, uid, user, 0);
    return 0;
}
