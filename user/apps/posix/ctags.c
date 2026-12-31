// FILE: user/apps/posix/ctags.c
// ctags: create a tags file (POSIX)
//
// usage: ctags [-a] [-f tagsfile] pathname...
//        ctags -x pathname...
// Writes a tags file ("tags" unless -f) for vi and ex: one line per object defined in the C
// sources (also lex and yacc files, whose C parts are read), with the object's name, its file,
// and a search pattern for the line that defines it, sorted by name. The objects are function
// definitions, macros from #define, typedef names, and the tags of structs, unions, and enums
// defined at file scope. -a adds to the file instead of replacing it, keeping it sorted. -x
// prints a cross-reference instead: name, line number, file, and the line, one per object.

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct tag {
    char *name, *file, *line;
    int lineno;
};

static struct tag *tags;
static size_t ntags;

static void add_tag(const char *name, size_t nlen, const char *file, const char *line_start, int lineno) {
    const char *e = strchr(line_start, '\n');
    size_t llen = e ? (size_t)(e - line_start) : strlen(line_start);
    tags = realloc(tags, (ntags + 1) * sizeof *tags);
    if (!tags) exit(1);
    tags[ntags].name = strndup(name, nlen);
    tags[ntags].file = strdup(file);
    tags[ntags].line = strndup(line_start, llen);
    tags[ntags].lineno = lineno;
    ntags++;
}

static int is_ident(int c) { return isalnum(c) || c == '_'; }

static int keyword(const char *s, size_t n) {
    static const char *const kw[] = {"if", "while", "for", "switch", "return", "sizeof", "do", "else",
                                     "case", "default", "goto", "break", "continue", "_Alignof",
                                     "__attribute__", "__typeof__", "typeof", "_Static_assert", NULL};
    for (int i = 0; kw[i]; i++)
        if (strlen(kw[i]) == n && strncmp(kw[i], s, n) == 0) return 1;
    return 0;
}

static void scan(const char *file, char *src) {
    size_t len = strlen(src);
    // for lex and yacc files, the C between %{ %} and after the second %%
    int lexyacc = 0;
    size_t fl = strlen(file);
    if (fl > 2 && (strcmp(file + fl - 2, ".l") == 0 || strcmp(file + fl - 2, ".y") == 0)) lexyacc = 1;
    int section = 0, in_cblock = 0;
    const char *p = src, *line_start = src;
    int lineno = 1, depth = 0, paren = 0;
    int bol = 1;
    // what came before: the last identifier at depth 0, and whether we are inside a typedef
    const char *last_id = NULL;
    size_t last_len = 0;
    const char *last_line = src;
    int last_lineno = 1;
    int typedef_depth = -1;
    int struct_pending = 0; // after struct/union/enum, the next identifier is its tag
    const char *pending_id = NULL; // a name followed by "(" at depth 0, waiting for "{" or ";"
    size_t pending_len = 0;
    const char *pending_line = NULL;
    int pending_lineno = 0;
    int after_params = 0;
    const char *end = src + len;
    while (p < end) {
        if (lexyacc && bol) {
            if (strncmp(p, "%%", 2) == 0) {
                section++;
                in_cblock = 0;
            } else if (strncmp(p, "%{", 2) == 0) {
                in_cblock = 1;
            } else if (strncmp(p, "%}", 2) == 0) {
                in_cblock = 0;
            }
            if (section == 1 || (section == 0 && !in_cblock) || p[0] == '%') {
                // skip this line: rules or declarations of lex/yacc
                while (p < end && *p != '\n') p++;
            }
        }
        char c = *p;
        if (c == '\n') {
            lineno++;
            p++;
            line_start = p;
            bol = 1;
            continue;
        }
        if (bol && (c == ' ' || c == '\t')) {
            p++;
            continue;
        }
        if (bol && c == '#') {
            // a preprocessor line: #define NAME
            const char *q = p + 1;
            while (*q == ' ' || *q == '\t') q++;
            if (strncmp(q, "define", 6) == 0 && (q[6] == ' ' || q[6] == '\t')) {
                q += 6;
                while (*q == ' ' || *q == '\t') q++;
                const char *s = q;
                while (is_ident((unsigned char)*q)) q++;
                if (q > s) add_tag(s, (size_t)(q - s), file, line_start, lineno);
            }
            while (p < end && *p != '\n') {
                if (*p == '\\' && p[1] == '\n') {
                    lineno++;
                    p++;
                }
                p++;
            }
            continue;
        }
        bol = 0;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            p++;
            continue;
        }
        if (c == '/' && p[1] == '*') {
            p += 2;
            while (p < end && !(p[0] == '*' && p[1] == '/')) {
                if (*p == '\n') {
                    lineno++;
                    line_start = p + 1;
                }
                p++;
            }
            p += 2;
            continue;
        }
        if (c == '/' && p[1] == '/') {
            while (p < end && *p != '\n') p++;
            continue;
        }
        if (c == '"' || c == '\'') {
            p++;
            while (p < end && *p != c && *p != '\n') p += *p == '\\' ? 2 : 1;
            p++;
            continue;
        }
        if (is_ident((unsigned char)c) && !isdigit((unsigned char)c)) {
            const char *s = p;
            while (p < end && is_ident((unsigned char)*p)) p++;
            size_t n = (size_t)(p - s);
            if (depth == 0 || (typedef_depth >= 0 && struct_pending)) {
                if (n == 7 && strncmp(s, "typedef", 7) == 0 && depth == 0) {
                    typedef_depth = 0;
                } else if ((n == 6 && (strncmp(s, "struct", 6) == 0)) || (n == 5 && strncmp(s, "union", 5) == 0) ||
                           (n == 4 && strncmp(s, "enum", 4) == 0)) {
                    struct_pending = 1;
                    continue;
                } else if (struct_pending == 1) {
                    // a tag; it is a definition only if a "{" follows
                    const char *q = p;
                    while (q < end && isspace((unsigned char)*q)) q++;
                    if (*q == '{') add_tag(s, n, file, line_start, lineno);
                    struct_pending = 0;
                    continue;
                }
                if (depth == 0 && paren == 0 && !keyword(s, n)) {
                    last_id = s;
                    last_len = n;
                    last_line = line_start;
                    last_lineno = lineno;
                }
            }
            continue;
        }
        if (isdigit((unsigned char)c)) {
            while (p < end && (is_ident((unsigned char)*p) || *p == '.')) p++;
            continue;
        }
        p++;
        struct_pending = 0;
        switch (c) {
        case '(':
            if (depth == 0 && paren == 0 && last_id && typedef_depth < 0) {
                pending_id = last_id;
                pending_len = last_len;
                pending_line = last_line;
                pending_lineno = last_lineno;
                after_params = 0;
            }
            if (depth == 0) paren++;
            break;
        case ')':
            if (depth == 0 && paren > 0 && --paren == 0 && pending_id) after_params = 1;
            break;
        case '{':
            if (depth == 0 && pending_id && after_params)
                add_tag(pending_id, pending_len, file, pending_line, pending_lineno);
            pending_id = NULL;
            after_params = 0;
            depth++;
            break;
        case '}':
            if (depth > 0) depth--;
            break;
        case ';':
        case ',':
        case '=':
            if (depth == 0 && paren == 0) {
                if (typedef_depth == 0 && last_id) add_tag(last_id, last_len, file, last_line, last_lineno);
                if (c == ';') typedef_depth = -1;
                // a prototype, or a declaration; K&R definitions keep their pending name
                if (c != ';' || !after_params) pending_id = NULL;
                if (c == '=' && depth == 0) {
                    pending_id = NULL;
                    after_params = 0;
                }
                last_id = NULL;
            }
            break;
        case '[':
            if (depth == 0 && paren == 0 && typedef_depth < 0) pending_id = NULL;
            break;
        default: break;
        }
    }
}

static int cmp_tag(const void *a, const void *b) {
    const struct tag *x = a, *y = b;
    int c = strcmp(x->name, y->name);
    if (c) return c;
    c = strcmp(x->file, y->file);
    return c ? c : x->lineno - y->lineno;
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t len = 0, cap = 65536;
    char *buf = malloc(cap);
    size_t n;
    while (buf && (n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (cap - len < 2) buf = realloc(buf, cap *= 2);
    }
    fclose(f);
    if (buf) buf[len] = 0;
    return buf;
}

static void put_pattern(FILE *f, const char *line) {
    // "/^line$/" with the characters that the search would treat specially escaped
    fputs("/^", f);
    for (const char *p = line; *p; p++) {
        if (*p == '/' || *p == '\\') fputc('\\', f);
        fputc(*p, f);
    }
    fputs("$/", f);
}

int main(int argc, char **argv) {
    int aflag = 0, xflag = 0, opt;
    const char *tagsfile = "tags";
    while ((opt = getopt(argc, argv, "af:x")) != -1) {
        switch (opt) {
        case 'a': aflag = 1; break;
        case 'f': tagsfile = optarg; break;
        case 'x': xflag = 1; break;
        default:
            fprintf(stderr, "usage: ctags [-a] [-f tagsfile] pathname...\n       ctags -x pathname...\n");
            return 1;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: ctags [-a] [-f tagsfile] pathname...\n       ctags -x pathname...\n");
        return 1;
    }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        char *src = slurp(argv[i]);
        if (!src) {
            fprintf(stderr, "ctags: %s: %s\n", argv[i], strerror(errno));
            status = 1;
            continue;
        }
        scan(argv[i], src);
        free(src);
    }
    qsort(tags, ntags, sizeof *tags, cmp_tag);
    if (xflag) {
        for (size_t i = 0; i < ntags; i++)
            printf("%-16s %4d %-16s %s\n", tags[i].name, tags[i].lineno, tags[i].file, tags[i].line);
        return fflush(stdout) ? 1 : status;
    }
    // with -a, the old lines are kept, except those for the files read now
    char **old = NULL;
    size_t nold = 0;
    if (aflag) {
        FILE *f = fopen(tagsfile, "r");
        if (f) {
            char *line = NULL;
            size_t cap = 0;
            ssize_t n;
            while ((n = getline(&line, &cap, f)) > 0) {
                if (line[n - 1] == '\n') line[n - 1] = 0;
                char *t1 = strchr(line, '\t');
                int drop = 0;
                if (t1) {
                    char *t2 = strchr(t1 + 1, '\t');
                    for (int i = optind; t2 && i < argc; i++)
                        if ((size_t)(t2 - t1 - 1) == strlen(argv[i]) && strncmp(t1 + 1, argv[i], strlen(argv[i])) == 0)
                            drop = 1;
                }
                if (drop) continue;
                old = realloc(old, (nold + 1) * sizeof *old);
                old[nold++] = strdup(line);
            }
            free(line);
            fclose(f);
        }
    }
    FILE *out = fopen(tagsfile, "w");
    if (!out) {
        fprintf(stderr, "ctags: %s: %s\n", tagsfile, strerror(errno));
        return 1;
    }
    // merge the old lines (already sorted) with the new ones by name
    size_t a = 0, b = 0;
    while (a < nold || b < ntags) {
        int take_old;
        if (a >= nold) take_old = 0;
        else if (b >= ntags) take_old = 1;
        else {
            size_t nl = strcspn(old[a], "\t");
            int c = strncmp(old[a], tags[b].name, nl);
            if (c == 0 && strlen(tags[b].name) > nl) c = -1;
            take_old = c <= 0;
        }
        if (take_old) {
            fprintf(out, "%s\n", old[a++]);
        } else {
            fprintf(out, "%s\t%s\t", tags[b].name, tags[b].file);
            put_pattern(out, tags[b].line);
            fputc('\n', out);
            b++;
        }
    }
    if (fclose(out) != 0) {
        fprintf(stderr, "ctags: %s: %s\n", tagsfile, strerror(errno));
        return 1;
    }
    return status;
}
