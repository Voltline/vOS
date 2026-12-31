// FILE: user/apps/posix/csplit.c
// csplit: split a file by context (POSIX)
//
// usage: csplit [-ks] [-f prefix] [-n number] file arg...
// Copies the file ("-" for standard input) into pieces named prefix00, prefix01, ... (prefix
// "xx", two digits unless -n). Each arg ends the current piece at a line: /re/[offset] before
// the next line matching the basic regular expression re, plus or minus offset lines; %re%[offset]
// the same but the lines skipped are not written; a line number before that line; {num}
// repeats the arg before it num times. What is left after the last arg is the last piece. The
// size in bytes of each piece is printed unless -s. If an arg fails, the pieces written so far
// are removed, unless -k.

#include <errno.h>
#include <limits.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char **lines;
static size_t nlines;
static const char *prefix = "xx";
static int ndigits = 2, kflag, sflag;
static char **written;
static size_t nwritten;
static size_t piece;

static void cleanup(void) {
    if (kflag) return;
    for (size_t i = 0; i < nwritten; i++) unlink(written[i]);
}

static void fail(const char *fmt, const char *arg) {
    fprintf(stderr, "csplit: ");
    fprintf(stderr, fmt, arg);
    fputc('\n', stderr);
    cleanup();
    exit(1);
}

static void on_signal(int sig) {
    (void)sig;
    cleanup();
    _exit(1);
}

// write lines [from, to) as the next piece
static void put_piece(size_t from, size_t to) {
    char name[PATH_MAX];
    unsigned long limit = 1;
    for (int i = 0; i < ndigits; i++) limit *= 10;
    if (piece >= limit) fail("%s", "too many files");
    snprintf(name, sizeof name, "%s%0*zu", prefix, ndigits, piece++);
    FILE *f = fopen(name, "w");
    if (!f) fail("%s", strerror(errno));
    char **w = realloc(written, (nwritten + 1) * sizeof *written);
    if (!w) fail("%s", "out of memory");
    written = w;
    written[nwritten++] = strdup(name);
    unsigned long long bytes = 0;
    for (size_t i = from; i < to; i++) {
        size_t n = strlen(lines[i]);
        fwrite(lines[i], 1, n, f);
        bytes += n;
    }
    if (fclose(f) != 0) fail("%s", strerror(errno));
    if (!sflag) printf("%llu\n", bytes);
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "ksf:n:")) != -1) {
        switch (opt) {
        case 'k': kflag = 1; break;
        case 's': sflag = 1; break;
        case 'f': prefix = optarg; break;
        case 'n': {
            char *end;
            long v = strtol(optarg, &end, 10);
            if (*end || v < 1 || v > 9) {
                fprintf(stderr, "csplit: invalid number: %s\n", optarg);
                return 1;
            }
            ndigits = (int)v;
            break;
        }
        default:
            fprintf(stderr, "usage: csplit [-ks] [-f prefix] [-n number] file arg...\n");
            return 1;
        }
    }
    if (argc - optind < 2) {
        fprintf(stderr, "usage: csplit [-ks] [-f prefix] [-n number] file arg...\n");
        return 1;
    }
    signal(SIGHUP, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    const char *file = argv[optind++];
    FILE *in = strcmp(file, "-") == 0 ? stdin : fopen(file, "r");
    if (!in) {
        fprintf(stderr, "csplit: %s: %s\n", file, strerror(errno));
        return 1;
    }
    size_t cap = 0;
    char *buf = NULL;
    size_t bcap = 0;
    ssize_t n;
    while ((n = getline(&buf, &bcap, in)) > 0) {
        if (nlines == cap) {
            lines = realloc(lines, (cap = cap * 2 + 64) * sizeof *lines);
            if (!lines) fail("%s", "out of memory");
        }
        lines[nlines++] = strdup(buf);
    }
    free(buf);
    size_t cur = 0; // first line of the current piece
    for (int i = optind; i < argc; i++) {
        char *arg = argv[i];
        long repeat = 1;
        if (i + 1 < argc && argv[i + 1][0] == '{') {
            char *end;
            repeat = strtol(argv[i + 1] + 1, &end, 10) + 1;
            if (end == argv[i + 1] + 1 || strcmp(end, "}") != 0 || repeat < 1) fail("invalid repeat count: %s", argv[i + 1]);
        }
        if (arg[0] == '{') fail("misplaced repeat count: %s", arg);
        for (long r = 0; r < repeat; r++) {
            if (arg[0] == '/' || arg[0] == '%') {
                char delim = arg[0];
                char *end = strrchr(arg + 1, delim);
                if (!end) fail("missing delimiter: %s", arg);
                char *re = strndup(arg + 1, (size_t)(end - arg - 1));
                long offset = 0;
                if (end[1]) {
                    char *e2;
                    offset = strtol(end + 1, &e2, 10);
                    if (*e2 || (end[1] != '+' && end[1] != '-')) fail("invalid offset: %s", arg);
                }
                regex_t rx;
                if (regcomp(&rx, re, REG_NOSUB) != 0) fail("invalid regular expression: %s", arg);
                // a repeat starts past the line that the last match left at the top of the piece
                size_t k = cur;
                if (r > 0 && k < nlines) k++;
                for (; k < nlines; k++) {
                    char *l = lines[k];
                    size_t len = strlen(l);
                    int nl = len && l[len - 1] == '\n';
                    if (nl) l[len - 1] = 0;
                    int m = regexec(&rx, l, 0, NULL, 0) == 0;
                    if (nl) l[len - 1] = '\n';
                    if (m) break;
                }
                regfree(&rx);
                free(re);
                if (k >= nlines) fail("%s: no match", arg);
                long target = (long)k + offset;
                if (target < (long)cur || target > (long)nlines) fail("%s: line out of range", arg);
                if (delim == '/') put_piece(cur, (size_t)target);
                cur = (size_t)target;
            } else {
                char *end;
                long ln = strtol(arg, &end, 10);
                if (*end || ln < 1) fail("invalid argument: %s", arg);
                // a repeated line number splits every ln lines after the last split
                long target = r > 0 ? (long)cur + ln : ln - 1;
                if (target < (long)cur || target > (long)nlines) fail("%s: line out of range", arg);
                if (r == 0 && target == (long)cur && cur != 0) fail("%s: line out of range", arg);
                put_piece(cur, (size_t)target);
                cur = (size_t)target;
            }
        }
        if (repeat > 1) i++;
    }
    put_piece(cur, nlines);
    return 0;
}
