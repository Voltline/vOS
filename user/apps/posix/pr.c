// FILE: user/apps/posix/pr.c
// pr: print files (POSIX)
//
// usage: pr [+page] [-column] [-adFmrt] [-e[char][gap]] [-h header] [-i[char][gap]] [-l lines]
//           [-n[char][width]] [-o offset] [-s[char]] [-w width] [-fp] [file...]
// Writes the files to standard output in pages of 66 lines: a five-line header (two blank lines,
// the date, the file name or -h's header, and the page number, then two blank lines), the text,
// and a five-line trailer of blank lines. -t leaves out header and trailer, as does a page of
// ten lines or fewer. -column prints in that many columns, filled down (across with -a), each
// cut to fit -w's width (72); -m prints the files side by side, one per column. -d double
// spaces, -e expands input tabs, -i turns runs of output spaces into tabs, -n numbers lines,
// -o indents, -s separates columns by one character instead of padding, -F and -f end a page
// with a form feed, -p waits for a newline on /dev/tty before each page when the output is a
// terminal, and -r keeps quiet about files that cannot be opened. "-" is standard input.

#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static long first_page = 1, columns = 1, page_lines = 66, width = 72, offset;
static int across, dbl, formfeed, merge, quiet, no_header, pause_pages;
static int expand_tabs, expand_gap = 8;
static char expand_char = '\t';
static int out_tabs, out_gap = 8;
static char out_char = '\t';
static int number, num_width = 5;
static char num_char = '\t';
static int sep_given;
static char sep_char = '\t';
static const char *header;
static int status;
static FILE *tty;

struct src {
    FILE *f;
    const char *name;
    time_t mtime;
    long lineno;
    int eof;
};

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "pr: out of memory\n");
        exit(1);
    }
    return p;
}

// one input line, with tabs expanded under -e and without its newline; NULL at end of input
static char *get_line(struct src *s) {
    if (s->eof) return NULL;
    char *buf = NULL;
    size_t cap = 0;
    ssize_t n = getline(&buf, &cap, s->f);
    if (n < 0) {
        free(buf);
        s->eof = 1;
        return NULL;
    }
    if (n > 0 && buf[n - 1] == '\n') buf[--n] = 0;
    s->lineno++;
    if (!expand_tabs) return buf;
    size_t tabs = 0;
    for (ssize_t i = 0; i < n; i++) tabs += buf[i] == expand_char;
    char *out = xmalloc((size_t)n + tabs * (size_t)expand_gap + 1);
    size_t col = 0, o = 0;
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == expand_char) {
            do out[o++] = ' ';
            while (++col % (size_t)expand_gap);
        } else {
            out[o++] = buf[i];
            col = buf[i] == '\b' && col ? col - 1 : col + 1;
        }
    }
    out[o] = 0;
    free(buf);
    return out;
}

// the text of an output column: the number under -n, then the line, cut to WIDTH when
// WIDTH is not negative
static char *cell(const char *text, long lineno, long cwidth) {
    size_t tl = strlen(text);
    char *c = xmalloc(tl + (size_t)num_width + 32);
    size_t n = 0;
    if (number) {
        if (lineno > 0) {
            char nb[32];
            snprintf(nb, sizeof nb, "%*ld", num_width, lineno % 100000000L);
            size_t nl = strlen(nb);
            if (nl > (size_t)num_width) memmove(nb, nb + nl - (size_t)num_width, (size_t)num_width + 1);
            n = (size_t)sprintf(c, "%s%c", nb, num_char);
        } else {
            n = (size_t)sprintf(c, "%*s%c", num_width, "", num_char);
        }
    }
    memcpy(c + n, text, tl + 1);
    n += tl;
    if (cwidth >= 0 && (long)n > cwidth) c[cwidth] = 0;
    return c;
}

// write a finished output line: offset, spaces to tabs under -i, newline
static void put_out(const char *line) {
    for (long i = 0; i < offset; i++) putchar(' ');
    if (!out_tabs) {
        fputs(line, stdout);
        putchar('\n');
        return;
    }
    size_t col = (size_t)offset, spaces = 0;
    for (const char *p = line; *p; p++) {
        if (*p == ' ') {
            spaces++;
            col++;
            if (col % (size_t)out_gap == 0) {
                if (spaces > 1) putchar(out_char);
                else putchar(' ');
                spaces = 0;
            }
            continue;
        }
        while (spaces) {
            putchar(' ');
            spaces--;
        }
        putchar(*p);
        col++;
    }
    while (spaces--) putchar(' ');
    putchar('\n');
}

static void page_header(long page, const char *name, time_t when) {
    if (pause_pages && tty) {
        putc('\a', stdout);
        fflush(stdout);
        int c;
        while ((c = getc(tty)) != EOF && c != '\n') {}
    }
    if (no_header) return;
    char date[64];
    struct tm *tm = localtime(&when);
    strftime(date, sizeof date, "%b %e %H:%M %Y", tm);
    char line[4096];
    snprintf(line, sizeof line, "%s %s Page %ld", date, header ? header : name, page);
    fputs("\n\n", stdout);
    put_out(line);
    fputs("\n\n", stdout);
}

static void page_trailer(long printed, long text_lines) {
    if (no_header) return;
    if (formfeed) {
        putchar('\f');
        return;
    }
    for (long i = printed; i < text_lines + 5; i++) putchar('\n');
}

static long text_lines_per_page(void) {
    if (no_header) return page_lines;
    return page_lines - 10;
}

// lay out and print COUNT cells of a page in columns; cells[i] is NULL for a blank one
static void print_columns(char **cells, long rows, long ncols, long cwidth) {
    for (long r = 0; r < rows; r++) {
        size_t cap = (size_t)(ncols * (cwidth + 2) + 2);
        for (long c = 0; c < ncols; c++) cap += cells[r * ncols + c] ? strlen(cells[r * ncols + c]) : 0;
        char *line = xmalloc(cap);
        size_t n = 0;
        long last = ncols - 1;
        while (last >= 0 && !cells[r * ncols + last]) last--;
        for (long c = 0; c <= last; c++) {
            const char *t = cells[r * ncols + c] ? cells[r * ncols + c] : "";
            size_t tl = strlen(t);
            memcpy(line + n, t, tl);
            n += tl;
            if (c < last) {
                if (sep_given) {
                    line[n++] = sep_char;
                } else {
                    // pad to the column width, then one space between columns
                    while ((long)tl < cwidth) {
                        line[n++] = ' ';
                        tl++;
                    }
                    line[n++] = ' ';
                }
            }
        }
        line[n] = 0;
        put_out(line);
        free(line);
    }
}

static long column_width(long ncols) {
    if (ncols <= 1) return -1;
    long w = sep_given ? (width - (ncols - 1)) / ncols : (width - (ncols - 1)) / ncols;
    return w < 1 ? 1 : w;
}

// pr one file, or with -m all of them at once
static void print_sources(struct src *srcs, int nsrc, const char *name, time_t when) {
    long tl = text_lines_per_page();
    if (tl < 1) tl = 1;
    long ncols = merge ? nsrc : columns;
    long cwidth = column_width(ncols);
    long rows_per_page = dbl ? (tl + 1) / 2 : tl;
    long page = 1;
    // a pending blank from -d crossing a page is dropped, as other implementations do
    for (;;) {
        char **cells = xmalloc(sizeof(char *) * (size_t)(rows_per_page * ncols));
        memset(cells, 0, sizeof(char *) * (size_t)(rows_per_page * ncols));
        long rows = 0, got = 0;
        if (merge) {
            for (long r = 0; r < rows_per_page; r++) {
                int any = 0;
                for (int c = 0; c < nsrc; c++) {
                    char *t = get_line(&srcs[c]);
                    if (!t) continue;
                    any = 1;
                    cells[r * ncols + c] = cell(t, number ? srcs[c].lineno : 0, cwidth);
                    free(t);
                }
                if (!any) break;
                if (number) {
                    // under -m, -n numbers the merged line once
                    for (int c = 0; c < nsrc; c++) {
                        char *old = cells[r * ncols + c];
                        if (c == 0) {
                            if (!old) cells[r * ncols] = cell("", srcs[0].lineno, cwidth);
                        } else if (old) {
                            char *t = old + num_width + 1;
                            cells[r * ncols + c] = cell(t, 0, -1);
                            memmove(cells[r * ncols + c], cells[r * ncols + c] + num_width + 1,
                                    strlen(cells[r * ncols + c] + num_width + 1) + 1);
                            free(old);
                        }
                    }
                }
                rows++;
                got++;
            }
        } else if (ncols == 1) {
            for (long r = 0; r < rows_per_page; r++) {
                char *t = get_line(&srcs[0]);
                if (!t) break;
                cells[r] = cell(t, srcs[0].lineno, -1);
                free(t);
                rows++;
                got++;
            }
        } else {
            // read up to a page of lines, then place them
            long max = rows_per_page * ncols;
            char **buf = xmalloc(sizeof(char *) * (size_t)max);
            while (got < max) {
                char *t = get_line(&srcs[0]);
                if (!t) break;
                buf[got++] = cell(t, srcs[0].lineno, cwidth);
                free(t);
            }
            if (got) {
                if (across) {
                    rows = (got + ncols - 1) / ncols;
                    for (long i = 0; i < got; i++) cells[(i / ncols) * ncols + i % ncols] = buf[i];
                } else {
                    // a short last page is balanced over the columns
                    rows = got < max ? (got + ncols - 1) / ncols : rows_per_page;
                    for (long i = 0; i < got; i++) cells[(i % rows) * ncols + i / rows] = buf[i];
                }
            }
            free(buf);
        }
        if (got == 0) {
            free(cells);
            if (page == 1 && !no_header && page >= first_page) {
                // an empty file still gets a page with its header
                page_header(page, name, when);
                page_trailer(0, tl);
            }
            break;
        }
        if (page >= first_page) {
            page_header(page, name, when);
            if (dbl) {
                long printed = 0;
                for (long r = 0; r < rows; r++) {
                    print_columns(cells + r * ncols, 1, ncols, cwidth);
                    printed++;
                    if (printed < tl) {
                        putchar('\n');
                        printed++;
                    }
                }
                page_trailer(printed, tl);
            } else {
                print_columns(cells, rows, ncols, cwidth);
                page_trailer(rows, tl);
            }
        }
        for (long i = 0; i < rows_per_page * ncols; i++) free(cells[i]);
        free(cells);
        page++;
        int done = 1;
        for (int c = 0; c < nsrc; c++)
            if (!srcs[c].eof) done = 0;
        if (done) {
            // look ahead: the file may end exactly at the page boundary
            break;
        }
    }
}

static int open_src(struct src *s, const char *name) {
    s->name = name;
    s->lineno = 0;
    s->eof = 0;
    if (strcmp(name, "-") == 0) {
        s->f = stdin;
        s->name = "";
        s->mtime = time(NULL);
        return 1;
    }
    s->f = fopen(name, "r");
    if (!s->f) {
        if (!quiet) fprintf(stderr, "pr: %s: %s\n", name, strerror(errno));
        status = 1;
        return 0;
    }
    struct stat st;
    s->mtime = fstat(fileno(s->f), &st) == 0 ? st.st_mtime : time(NULL);
    return 1;
}

static int parse_charnum(const char *arg, char *ch, int *num) {
    // [char][number]: a leading non-digit is the character
    if (*arg && (*arg < '0' || *arg > '9')) *ch = *arg++;
    if (*arg) {
        char *end;
        long v = strtol(arg, &end, 10);
        if (*end || v < 1) return 0;
        *num = (int)v;
    }
    return 1;
}

static void usage(void) {
    fprintf(stderr, "usage: pr [+page] [-column] [-adFfmprt] [-e[char][gap]] [-h header] [-i[char][gap]]\n"
                    "          [-l lines] [-n[char][width]] [-o offset] [-s[char]] [-w width] [file...]\n");
    exit(1);
}

static long num_arg(const char *s, long min) {
    char *end;
    long v = strtol(s, &end, 10);
    if (*end || end == s || v < min) usage();
    return v;
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    int i = 1;
    for (; i < argc; i++) {
        char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] == '+' && a[1]) {
            first_page = num_arg(a + 1, 1);
            continue;
        }
        if (a[0] != '-' || !a[1]) break;
        for (char *p = a + 1; *p; p++) {
            if (*p >= '0' && *p <= '9') {
                char *end;
                columns = strtol(p, &end, 10);
                if (columns < 1) usage();
                p = end - 1;
                continue;
            }
            switch (*p) {
            case 'a': across = 1; break;
            case 'd': dbl = 1; break;
            case 'F':
            case 'f': formfeed = 1; break;
            case 'm': merge = 1; break;
            case 'p': pause_pages = 1; break;
            case 'r': quiet = 1; break;
            case 't': no_header = 1; break;
            case 'e':
                expand_tabs = 1;
                if (!parse_charnum(p + 1, &expand_char, &expand_gap)) usage();
                p += strlen(p) - 1;
                break;
            case 'i':
                out_tabs = 1;
                if (!parse_charnum(p + 1, &out_char, &out_gap)) usage();
                p += strlen(p) - 1;
                break;
            case 'n':
                number = 1;
                if (!parse_charnum(p + 1, &num_char, &num_width)) usage();
                p += strlen(p) - 1;
                break;
            case 's':
                sep_given = 1;
                if (p[1]) sep_char = *++p;
                if (p[1]) usage();
                break;
            case 'h':
            case 'l':
            case 'o':
            case 'w': {
                char opt = *p;
                const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) usage();
                if (opt == 'h') header = v;
                else if (opt == 'l') page_lines = num_arg(v, 1);
                else if (opt == 'o') offset = num_arg(v, 0);
                else width = num_arg(v, 1);
                p += strlen(p) - 1;
                break;
            }
            default: usage();
            }
        }
    }
    if (page_lines <= 10) no_header = 1;
    if (merge) columns = 1;
    if (pause_pages && isatty(1)) tty = fopen("/dev/tty", "r");
    int nfiles = argc - i;
    char *stdin_only[] = {"-"};
    char **files = nfiles ? argv + i : stdin_only;
    if (!nfiles) nfiles = 1;
    if (merge) {
        struct src *srcs = xmalloc(sizeof *srcs * (size_t)nfiles);
        int n = 0;
        for (int k = 0; k < nfiles; k++)
            if (open_src(&srcs[n], files[k])) n++;
        if (n) print_sources(srcs, n, "", time(NULL));
    } else {
        for (int k = 0; k < nfiles; k++) {
            struct src s;
            if (!open_src(&s, files[k])) continue;
            print_sources(&s, 1, s.name, s.mtime);
            if (s.f != stdin) fclose(s.f);
        }
    }
    if (fflush(stdout) != 0) return 1;
    return status;
}
