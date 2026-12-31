// FILE: user/apps/posix/localedef.c
// localedef: define the locale environment (POSIX)
//
// usage: localedef [-c] [-f charmap] [-i sourcefile] [-u code_set_name] name
// Reads a locale definition in POSIX's format (standard input without -i) and installs it as a
// locale file that musl reads: a message catalog that maps the C locale's strings to the
// locale's. A name with a slash is the file to write; otherwise the file goes into the first
// directory of MUSL_LOCPATH, or /usr/lib/locale, and setlocale() finds it there under that name
// when MUSL_LOCPATH names the directory.
//
// musl keeps the C conventions for LC_CTYPE (beyond UTF-8), LC_COLLATE, LC_NUMERIC, and
// LC_MONETARY, so those categories are read and checked but not installed, with a warning; what
// is installed is LC_TIME (abday, day, abmon, mon, am_pm, d_t_fmt, d_fmt, t_fmt, t_fmt_ampm)
// and LC_MESSAGES (yesexpr, noexpr, yesstr, nostr). Only UTF-8 can be the codeset: a charmap
// file or -u naming another one stops with exit status 2. Characters may be written as
// <Uxxxx>, as a name from the charmap, or as a name of the portable character set. "copy"
// takes a category from another locale source file, looked up next to the input file.
//
// Exit status: 0, 1 when warnings were given (or errors under -c) and the file was written, 2
// when the codeset is not supported, 4 when errors kept the file from being written.

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int cflag, warnings, errors;
static char comment_char = '#', escape_char = '\\';
static const char *input_dir = ".";

struct pair {
    char *from, *to;
};
static struct pair *pairs;
static size_t npairs;

// charmap symbols
struct sym {
    char *name;
    char *bytes;
};
static struct sym *syms;
static size_t nsyms;

static const struct {
    const char *name;
    char c;
} portable[] = {
    {"NUL", 0}, {"alert", 7}, {"backspace", 8}, {"tab", 9}, {"newline", 10}, {"vertical-tab", 11},
    {"form-feed", 12}, {"carriage-return", 13}, {"space", ' '}, {"exclamation-mark", '!'},
    {"quotation-mark", '"'}, {"number-sign", '#'}, {"dollar-sign", '$'}, {"percent-sign", '%'},
    {"ampersand", '&'}, {"apostrophe", '\''}, {"left-parenthesis", '('}, {"right-parenthesis", ')'},
    {"asterisk", '*'}, {"plus-sign", '+'}, {"comma", ','}, {"hyphen", '-'}, {"hyphen-minus", '-'},
    {"period", '.'}, {"full-stop", '.'}, {"slash", '/'}, {"solidus", '/'}, {"zero", '0'}, {"one", '1'},
    {"two", '2'}, {"three", '3'}, {"four", '4'}, {"five", '5'}, {"six", '6'}, {"seven", '7'},
    {"eight", '8'}, {"nine", '9'}, {"colon", ':'}, {"semicolon", ';'}, {"less-than-sign", '<'},
    {"equals-sign", '='}, {"greater-than-sign", '>'}, {"question-mark", '?'}, {"commercial-at", '@'},
    {"left-square-bracket", '['}, {"backslash", '\\'}, {"reverse-solidus", '\\'},
    {"right-square-bracket", ']'}, {"circumflex", '^'}, {"circumflex-accent", '^'}, {"underscore", '_'},
    {"low-line", '_'}, {"grave-accent", '`'}, {"left-brace", '{'}, {"left-curly-bracket", '{'},
    {"vertical-line", '|'}, {"right-brace", '}'}, {"right-curly-bracket", '}'}, {"tilde", '~'},
    {NULL, 0},
};

static void msg(int is_error, const char *file, int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "localedef: %s%s", is_error ? "" : "warning: ", file ? file : "");
    if (file && line) fprintf(stderr, ":%d", line);
    if (file) fprintf(stderr, ": ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    if (is_error) errors++;
    else warnings++;
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "localedef: out of memory\n");
        exit(4);
    }
    return p;
}

static void put_utf8(char **o, uint32_t c) {
    char *p = *o;
    if (c < 0x80) *p++ = (char)c;
    else if (c < 0x800) {
        *p++ = (char)(0xc0 | c >> 6);
        *p++ = (char)(0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
        *p++ = (char)(0xe0 | c >> 12);
        *p++ = (char)(0x80 | ((c >> 6) & 0x3f));
        *p++ = (char)(0x80 | (c & 0x3f));
    } else {
        *p++ = (char)(0xf0 | c >> 18);
        *p++ = (char)(0x80 | ((c >> 12) & 0x3f));
        *p++ = (char)(0x80 | ((c >> 6) & 0x3f));
        *p++ = (char)(0x80 | (c & 0x3f));
    }
    *o = p;
}

// the bytes for the symbolic name NAME (without < >), written to *O; 0 if unknown
static int symbol(const char *name, char **o) {
    if ((name[0] == 'U' || name[0] == 'u') && name[1]) {
        char *end;
        unsigned long c = strtoul(name + 1, &end, 16);
        if (!*end && c <= 0x10ffff && end - name >= 5) {
            put_utf8(o, (uint32_t)c);
            return 1;
        }
    }
    for (size_t i = 0; i < nsyms; i++)
        if (strcmp(syms[i].name, name) == 0) {
            size_t n = strlen(syms[i].bytes);
            memcpy(*o, syms[i].bytes, n);
            *o += n;
            return 1;
        }
    for (int i = 0; portable[i].name; i++)
        if (strcmp(portable[i].name, name) == 0) {
            *(*o)++ = portable[i].c;
            return 1;
        }
    return 0;
}

// parse the operands after a keyword: strings separated by ';'; returns how many
static int parse_strings(const char *file, int line, char *p, char **out, int max) {
    int n = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (n == max) {
            msg(1, file, line, "too many operands");
            return -1;
        }
        char *buf = xmalloc(strlen(p) * 4 + 8), *o = buf;
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == escape_char && p[1]) {
                    p++;
                    if (*p == 'd' || *p == 'x' || (*p >= '0' && *p <= '7')) {
                        int base = *p == 'd' ? 10 : *p == 'x' ? 16 : 8;
                        if (base != 8) p++;
                        char *end;
                        long v = strtol(p, &end, base);
                        *o++ = (char)v;
                        p = end;
                    } else {
                        *o++ = *p++;
                    }
                } else if (*p == '<') {
                    char *e = strchr(p, '>');
                    if (!e) {
                        msg(1, file, line, "unterminated symbolic name");
                        free(buf);
                        return -1;
                    }
                    *e = 0;
                    if (!symbol(p + 1, &o)) {
                        msg(1, file, line, "unknown symbolic name <%s>", p + 1);
                        *e = '>';
                        free(buf);
                        return -1;
                    }
                    *e = '>';
                    p = e + 1;
                } else {
                    *o++ = *p++;
                }
            }
            if (*p != '"') {
                msg(1, file, line, "unterminated string");
                free(buf);
                return -1;
            }
            p++;
        } else {
            // a number or a bare symbol list such as <U0041><U0042>
            while (*p && *p != ';' && *p != ' ' && *p != '\t') {
                if (*p == '<') {
                    char *e = strchr(p, '>');
                    if (!e) break;
                    *e = 0;
                    if (!symbol(p + 1, &o)) msg(1, file, line, "unknown symbolic name <%s>", p + 1);
                    *e = '>';
                    p = e + 1;
                } else {
                    *o++ = *p++;
                }
            }
        }
        *o = 0;
        out[n++] = buf;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ';') p++;
        else if (*p) {
            msg(1, file, line, "expected ';' between operands");
            return -1;
        }
    }
    return n;
}

static void add_pair(const char *from, const char *to) {
    for (size_t i = 0; i < npairs; i++)
        if (strcmp(pairs[i].from, from) == 0) {
            free(pairs[i].to);
            pairs[i].to = strdup(to);
            return;
        }
    pairs = realloc(pairs, (npairs + 1) * sizeof *pairs);
    if (!pairs) exit(4);
    pairs[npairs].from = strdup(from);
    pairs[npairs].to = strdup(to);
    npairs++;
}

static const char *const c_abday[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const c_day[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *const c_abmon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static const char *const c_mon[] = {"January", "February", "March",     "April",   "May",      "June",
                                    "July",    "August",   "September", "October", "November", "December"};
static const char *const c_ampm[] = {"AM", "PM"};

static const struct {
    const char *keyword;
    const char *const *c_strings;
    int count;
} installed[] = {
    {"abday", c_abday, 7},
    {"day", c_day, 7},
    {"abmon", c_abmon, 12},
    {"mon", c_mon, 12},
    {"am_pm", c_ampm, 2},
    {"d_t_fmt", (const char *const[]){"%a %b %e %T %Y"}, 1},
    {"d_fmt", (const char *const[]){"%m/%d/%y"}, 1},
    {"t_fmt", (const char *const[]){"%H:%M:%S"}, 1},
    {"t_fmt_ampm", (const char *const[]){"%I:%M:%S %p"}, 1},
    {"yesexpr", (const char *const[]){"^[yY]"}, 1},
    {"noexpr", (const char *const[]){"^[nN]"}, 1},
    {"yesstr", (const char *const[]){"yes"}, 1},
    {"nostr", (const char *const[]){"no"}, 1},
    {NULL, NULL, 0},
};

static int parse_file(const char *file, FILE *f, const char *only_category);

// "copy" of a category from another source file next to the input
static void do_copy(const char *file, int line, const char *category, char *arg) {
    char *names[1];
    if (parse_strings(file, line, arg, names, 1) != 1) return;
    if (strcmp(names[0], "POSIX") == 0 || strcmp(names[0], "C") == 0) {
        free(names[0]);
        return; // the C locale's values are what a missing entry means anyway
    }
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s%s%s", strchr(names[0], '/') ? "" : input_dir,
             strchr(names[0], '/') ? "" : "/", names[0]);
    FILE *cf = fopen(path, "r");
    if (!cf) {
        msg(1, file, line, "copy \"%s\": %s", names[0], strerror(errno));
        free(names[0]);
        return;
    }
    char sc = comment_char, se = escape_char;
    parse_file(path, cf, category);
    comment_char = sc;
    escape_char = se;
    fclose(cf);
    free(names[0]);
}

static int parse_file(const char *file, FILE *f, const char *only) {
    char *line = NULL, *logical = NULL;
    size_t cap = 0, lcap = 0, llen = 0;
    ssize_t n;
    int lineno = 0, start_line = 0;
    char category[32] = "";
    int ignored_warned = 0;
    while ((n = getline(&line, &cap, f)) > 0) {
        lineno++;
        if (line[n - 1] == '\n') line[--n] = 0;
        if (llen == 0) start_line = lineno;
        // continuation: an escape character at the end of the line
        int cont = n > 0 && line[n - 1] == escape_char;
        if (cont) line[--n] = 0;
        if (llen + (size_t)n + 1 > lcap) logical = realloc(logical, lcap = (llen + (size_t)n + 1) * 2);
        memcpy(logical + llen, line, (size_t)n + 1);
        llen += (size_t)n;
        if (cont) continue;
        llen = 0;
        char *p = logical;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == comment_char) continue;
        char *kw = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (*p) *p++ = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (!category[0]) {
            if (strcmp(kw, "comment_char") == 0 && *p) comment_char = *p;
            else if (strcmp(kw, "escape_char") == 0 && *p) escape_char = *p;
            else if (strncmp(kw, "LC_", 3) == 0) {
                snprintf(category, sizeof category, "%s", kw);
                ignored_warned = 0;
            } else if (!only) msg(1, file, start_line, "unexpected \"%s\" outside a category", kw);
            continue;
        }
        if (strcmp(kw, "END") == 0) {
            if (strcmp(p, category) != 0) msg(1, file, start_line, "END %s does not close %s", p, category);
            category[0] = 0;
            continue;
        }
        if (only && strcmp(category, only) != 0) continue;
        if (strcmp(category, "LC_TIME") != 0 && strcmp(category, "LC_MESSAGES") != 0) {
            if (!ignored_warned && !only)
                msg(0, file, start_line, "%s is read but not installed: musl uses the C conventions for it",
                    category);
            ignored_warned = 1;
            continue;
        }
        if (strcmp(kw, "copy") == 0) {
            do_copy(file, start_line, category, p);
            continue;
        }
        int found = 0;
        for (int i = 0; installed[i].keyword; i++) {
            if (strcmp(installed[i].keyword, kw) != 0) continue;
            found = 1;
            char *vals[12];
            int got = parse_strings(file, start_line, p, vals, installed[i].count);
            if (got < 0) break;
            if (got != installed[i].count) {
                msg(1, file, start_line, "%s needs %d operands, not %d", kw, installed[i].count, got);
            } else {
                for (int k = 0; k < got; k++) add_pair(installed[i].c_strings[k], vals[k]);
            }
            for (int k = 0; k < got; k++) free(vals[k]);
        }
        if (!found) {
            static const char *const known[] = {"era", "era_d_fmt", "era_t_fmt", "era_d_t_fmt", "alt_digits",
                                                "date_fmt", "alt_mon", "ab_alt_mon", NULL};
            int k = 0;
            while (known[k] && strcmp(known[k], kw) != 0) k++;
            if (known[k]) msg(0, file, start_line, "%s is not supported and is left out", kw);
            else msg(1, file, start_line, "unknown keyword %s in %s", kw, category);
        }
    }
    if (category[0] && !only) msg(1, file, lineno, "missing END %s", category);
    free(line);
    free(logical);
    return 0;
}

static int read_charmap(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "localedef: %s: %s\n", path, strerror(errno));
        return 4;
    }
    char *line = NULL;
    size_t cap = 0;
    int in_map = 0, codeset_ok = -1;
    while (getline(&line, &cap, f) > 0) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || !*p) continue;
        if (strncmp(p, "<code_set_name>", 15) == 0) {
            char *v = p + 15;
            while (*v == ' ' || *v == '\t') v++;
            v[strcspn(v, " \t\n")] = 0;
            codeset_ok = strcmp(v, "UTF-8") == 0 || strcmp(v, "UTF8") == 0 || strcmp(v, "utf8") == 0;
            if (!codeset_ok) {
                fprintf(stderr, "localedef: %s: codeset %s is not supported, only UTF-8\n", path, v);
                fclose(f);
                return 2;
            }
        } else if (strncmp(p, "CHARMAP", 7) == 0) {
            in_map = 1;
        } else if (strncmp(p, "END CHARMAP", 11) == 0) {
            in_map = 0;
        } else if (in_map && *p == '<') {
            char *e = strchr(p, '>');
            if (!e) continue;
            *e = 0;
            char *b = e + 1;
            while (*b == ' ' || *b == '\t') b++;
            char bytes[16], *o = bytes;
            while (*b == '/' && (b[1] == 'x' || b[1] == 'd' || (b[1] >= '0' && b[1] <= '7')) && o < bytes + 15) {
                int base = b[1] == 'x' ? 16 : b[1] == 'd' ? 10 : 8;
                char *end;
                *o++ = (char)strtol(b + (base == 8 ? 1 : 2), &end, base);
                b = end;
            }
            *o = 0;
            if (o == bytes) continue;
            syms = realloc(syms, (nsyms + 1) * sizeof *syms);
            syms[nsyms].name = strdup(p + 1);
            syms[nsyms].bytes = strdup(bytes);
            nsyms++;
        }
    }
    free(line);
    fclose(f);
    return 0;
}

static int cmp_pair(const void *a, const void *b) {
    return strcmp(((const struct pair *)a)->from, ((const struct pair *)b)->from);
}

static void put32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }

// a GNU message catalog (.mo), which musl's __mo_lookup reads, sorted for its binary search
static int write_mo(const char *path) {
    add_pair("", "Content-Type: text/plain; charset=UTF-8\n");
    qsort(pairs, npairs, sizeof *pairs, cmp_pair);
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "localedef: %s: %s\n", path, strerror(errno));
        return 0;
    }
    uint32_t n = (uint32_t)npairs, orig = 28, trans = orig + 8 * n, data = trans + 8 * n;
    put32(f, 0x950412de);
    put32(f, 0);
    put32(f, n);
    put32(f, orig);
    put32(f, trans);
    put32(f, 0);
    put32(f, data);
    uint32_t off = data;
    for (size_t i = 0; i < npairs; i++) {
        uint32_t len = (uint32_t)strlen(pairs[i].from);
        put32(f, len);
        put32(f, off);
        off += len + 1;
    }
    for (size_t i = 0; i < npairs; i++) {
        uint32_t len = (uint32_t)strlen(pairs[i].to);
        put32(f, len);
        put32(f, off);
        off += len + 1;
    }
    for (size_t i = 0; i < npairs; i++) fwrite(pairs[i].from, 1, strlen(pairs[i].from) + 1, f);
    for (size_t i = 0; i < npairs; i++) fwrite(pairs[i].to, 1, strlen(pairs[i].to) + 1, f);
    if (fclose(f) != 0) {
        fprintf(stderr, "localedef: %s: %s\n", path, strerror(errno));
        return 0;
    }
    return 1;
}

static int mkdirs(char *dir) {
    for (char *p = dir + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(dir, 0755);
        *p = '/';
    }
    return mkdir(dir, 0755) == 0 || errno == EEXIST;
}

int main(int argc, char **argv) {
    int opt;
    const char *charmap = NULL, *input = NULL, *codeset = NULL;
    while ((opt = getopt(argc, argv, "cf:i:u:")) != -1) {
        switch (opt) {
        case 'c': cflag = 1; break;
        case 'f': charmap = optarg; break;
        case 'i': input = optarg; break;
        case 'u': codeset = optarg; break;
        default:
            fprintf(stderr, "usage: localedef [-c] [-f charmap] [-i sourcefile] [-u code_set_name] name\n");
            return 4;
        }
    }
    if (argc - optind != 1) {
        fprintf(stderr, "usage: localedef [-c] [-f charmap] [-i sourcefile] [-u code_set_name] name\n");
        return 4;
    }
    const char *name = argv[optind];
    if (codeset && strcmp(codeset, "UTF-8") != 0 && strcmp(codeset, "UTF8") != 0 && strcmp(codeset, "utf8") != 0) {
        fprintf(stderr, "localedef: codeset %s is not supported, only UTF-8\n", codeset);
        return 2;
    }
    if (charmap) {
        // a charmap named without a slash may be UTF-8 itself
        if (!strchr(charmap, '/') && (strcmp(charmap, "UTF-8") == 0 || strcmp(charmap, "UTF8") == 0)) {
        } else if (!strchr(charmap, '/') && access(charmap, R_OK) != 0) {
            fprintf(stderr, "localedef: charmap %s is not supported, only UTF-8\n", charmap);
            return 2;
        } else {
            int r = read_charmap(charmap);
            if (r) return r;
        }
    }
    FILE *in = stdin;
    if (input) {
        in = fopen(input, "r");
        if (!in) {
            fprintf(stderr, "localedef: %s: %s\n", input, strerror(errno));
            return 4;
        }
        char *slash = strrchr(input, '/');
        if (slash) input_dir = strndup(input, slash == input ? 1 : (size_t)(slash - input));
    }
    parse_file(input ? input : "-", in, NULL);
    if (errors && !cflag) {
        fprintf(stderr, "localedef: no locale written\n");
        return 4;
    }
    char path[PATH_MAX];
    if (strchr(name, '/')) {
        snprintf(path, sizeof path, "%s", name);
    } else {
        const char *lp = getenv("MUSL_LOCPATH");
        char dir[PATH_MAX];
        if (lp && *lp) snprintf(dir, sizeof dir, "%.*s", (int)strcspn(lp, ":"), lp);
        else snprintf(dir, sizeof dir, "/usr/lib/locale");
        if (!mkdirs(dir)) {
            fprintf(stderr, "localedef: %s: %s\n", dir, strerror(errno));
            return 4;
        }
        snprintf(path, sizeof path, "%s/%s", dir, name);
    }
    if (!write_mo(path)) return 4;
    return warnings || errors ? 1 : 0;
}
