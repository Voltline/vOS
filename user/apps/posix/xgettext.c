// FILE: user/apps/posix/xgettext.c
// xgettext: extract gettext call strings from C programs (POSIX)
//
// usage: xgettext [-ajn] [-c tag] [-d domain] [-k keyword[:spec]]... [-o outfile] [-p directory]
//                 [-x exclude-file] [-f file-list] file...
// Reads C (or C++) source files ("-" for standard input) and writes the strings passed to
// gettext and its relatives as a portable object file, domain.po (messages.po without -d), for
// translators to fill in and msgfmt to compile. The keywords are gettext, dgettext:2,
// dcgettext:2, ngettext:1,2, dngettext:2,3, dcngettext:2,3, pgettext:1c,2, npgettext:1c,2,3,
// gettext_noop, _, and N_; -k adds one, where the spec names the argument of the msgid, a
// second argument for msgid_plural, and an argument followed by c for the msgctxt, and a bare
// -k drops the defaults. -a extracts every string literal, -c copies the comments before a
// call that start with tag (every comment if tag is empty), -n adds "#: file:line" references,
// -j merges into an existing output file, -p writes into a directory, -x leaves out the msgids
// of a .po file, and -f reads the names of the files to scan, one per line.

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct keyword {
    char *name;
    int id, plural, ctxt; // argument numbers, 0 for none
};

struct msg {
    char *ctxt; // NULL for none
    char *id, *plural;
    char **refs;
    size_t nrefs;
    char **comments;
    size_t ncomments;
    int cformat;
    int keep_str; // from -j: msgstr lines to keep
    char *strs;   // the msgstr text as it was in the joined file
};

static struct keyword *keywords;
static size_t nkeywords;
static struct msg *msgs;
static size_t nmsgs;
static char **excluded;
static size_t nexcluded;
static int aflag, nflag, jflag;
static const char *comment_tag;

static void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) {
        fprintf(stderr, "xgettext: out of memory\n");
        exit(1);
    }
    return p;
}

static void add_keyword(const char *spec) {
    struct keyword k = {0};
    const char *colon = strchr(spec, ':');
    k.name = colon ? strndup(spec, (size_t)(colon - spec)) : strdup(spec);
    k.id = 1;
    if (colon) {
        int pos = 0;
        k.id = 0;
        for (const char *p = colon + 1; *p;) {
            char *end;
            long v = strtol(p, &end, 10);
            if (end == p || v < 1) {
                fprintf(stderr, "xgettext: invalid keyword specification: %s\n", spec);
                exit(1);
            }
            if (*end == 'c') {
                k.ctxt = (int)v;
                end++;
            } else if (pos++ == 0) {
                k.id = (int)v;
            } else {
                k.plural = (int)v;
            }
            p = *end == ',' ? end + 1 : end;
            if (*end && *end != ',') break;
        }
        if (!k.id) k.id = 1;
    }
    keywords = xrealloc(keywords, (nkeywords + 1) * sizeof *keywords);
    keywords[nkeywords++] = k;
}

static int is_excluded(const char *id) {
    for (size_t i = 0; i < nexcluded; i++)
        if (strcmp(excluded[i], id) == 0) return 1;
    return 0;
}

static int looks_like_format(const char *s) {
    for (; *s; s++) {
        if (*s != '%') continue;
        s++;
        if (*s == '%') continue;
        while (*s && strchr("0123456789.-+ #'*$hlLqjzt", *s)) s++;
        if (*s && strchr("diouxXeEfFgGaAcsp", *s)) return 1;
        if (!*s) break;
    }
    return 0;
}

static void add_msg(const char *ctxt, const char *id, const char *plural, const char *file, int line,
                    char **comments, size_t ncomments) {
    if (!*id || is_excluded(id)) return;
    struct msg *m = NULL;
    for (size_t i = 0; i < nmsgs; i++) {
        if (strcmp(msgs[i].id, id) == 0 && ((!ctxt && !msgs[i].ctxt) || (ctxt && msgs[i].ctxt && strcmp(ctxt, msgs[i].ctxt) == 0))) {
            m = &msgs[i];
            break;
        }
    }
    if (!m) {
        msgs = xrealloc(msgs, (nmsgs + 1) * sizeof *msgs);
        m = &msgs[nmsgs++];
        memset(m, 0, sizeof *m);
        m->ctxt = ctxt ? strdup(ctxt) : NULL;
        m->id = strdup(id);
    }
    if (plural && !m->plural) m->plural = strdup(plural);
    if (looks_like_format(id) || (plural && looks_like_format(plural))) m->cformat = 1;
    if (file) {
        char ref[4096];
        snprintf(ref, sizeof ref, "%s:%d", file, line);
        m->refs = xrealloc(m->refs, (m->nrefs + 1) * sizeof *m->refs);
        m->refs[m->nrefs++] = strdup(ref);
    }
    for (size_t i = 0; i < ncomments; i++) {
        m->comments = xrealloc(m->comments, (m->ncomments + 1) * sizeof *m->comments);
        m->comments[m->ncomments++] = strdup(comments[i]);
    }
}

// ---- the C tokenizer ----

enum tok { T_EOF, T_IDENT, T_STRING, T_LPAREN, T_RPAREN, T_COMMA, T_OTHER };

struct lexer {
    const char *src, *p;
    int line;
    char *text; // identifier or decoded string
    size_t textcap;
    char **comments; // comments since the last token
    size_t ncomments;
    int comment_line;
};

static void lex_text(struct lexer *lx, size_t len) {
    if (len + 1 > lx->textcap) lx->text = xrealloc(lx->text, lx->textcap = len * 2 + 64);
}

static void drop_comments(struct lexer *lx);

static void keep_comment(struct lexer *lx, const char *start, size_t len) {
    if (!comment_tag) return;
    while (len && isspace((unsigned char)*start)) start++, len--;
    while (len && isspace((unsigned char)start[len - 1])) len--;
    if (strncmp(start, comment_tag, strlen(comment_tag)) != 0 && lx->ncomments == 0) return;
    lx->comments = xrealloc(lx->comments, (lx->ncomments + 1) * sizeof *lx->comments);
    lx->comments[lx->ncomments++] = strndup(start, len);
    lx->comment_line = lx->line;
}

// comments stay with the next keyword when nothing but the keyword's line comes between
static void age_comments(struct lexer *lx) {
    if (lx->ncomments && lx->line > lx->comment_line + 1) drop_comments(lx);
}

static void drop_comments(struct lexer *lx) {
    for (size_t i = 0; i < lx->ncomments; i++) free(lx->comments[i]);
    lx->ncomments = 0;
}

static enum tok next(struct lexer *lx) {
    const char *p = lx->p;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\f' || *p == '\v') p++;
        if (*p == '\n') {
            lx->line++;
            p++;
            // a preprocessor line is skipped, continuations included
            const char *q = p;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '#') {
                p = q;
                while (*p && *p != '\n') {
                    if (*p == '\\' && p[1] == '\n') {
                        lx->line++;
                        p++;
                    }
                    p++;
                }
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            const char *s = p + 2;
            while (*p && *p != '\n') p++;
            keep_comment(lx, s, (size_t)(p - s));
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const char *s = p + 2;
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                if (*p == '\n') lx->line++;
                p++;
            }
            keep_comment(lx, s, (size_t)(p - s));
            if (*p) p += 2;
            continue;
        }
        break;
    }
    lx->p = p;
    if (!*p) return T_EOF;
    if (isalpha((unsigned char)*p) || *p == '_') {
        const char *s = p;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        // a string prefix (L"", u8"") makes this a string
        if (*p == '"' && (p - s <= 2) && (s[0] == 'L' || s[0] == 'u' || s[0] == 'U')) {
            lx->p = p;
            return next(lx);
        }
        lex_text(lx, (size_t)(p - s));
        memcpy(lx->text, s, (size_t)(p - s));
        lx->text[p - s] = 0;
        lx->p = p;
        return T_IDENT;
    }
    if (*p == '"') {
        // adjacent literals are joined
        size_t len = 0;
        lex_text(lx, strlen(p));
        for (;;) {
            p++;
            while (*p && *p != '"' && *p != '\n') {
                char c = *p++;
                if (c == '\\') {
                    c = *p++;
                    switch (c) {
                    case 'n': c = '\n'; break;
                    case 't': c = '\t'; break;
                    case 'r': c = '\r'; break;
                    case 'a': c = '\a'; break;
                    case 'b': c = '\b'; break;
                    case 'f': c = '\f'; break;
                    case 'v': c = '\v'; break;
                    case '\n': lx->line++; continue;
                    case 'x': {
                        int v = 0;
                        while (isxdigit((unsigned char)*p)) {
                            v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : (*p | 0x20) - 'a' + 10);
                            p++;
                        }
                        c = (char)v;
                        break;
                    }
                    default:
                        if (c >= '0' && c <= '7') {
                            int v = c - '0', k = 1;
                            while (k < 3 && *p >= '0' && *p <= '7') {
                                v = v * 8 + (*p++ - '0');
                                k++;
                            }
                            c = (char)v;
                        }
                    }
                }
                lx->text[len++] = c;
            }
            if (*p == '"') p++;
            const char *q = p;
            int lines = 0;
            for (;;) {
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') lines += *q++ == '\n';
                if (q[0] == '/' && q[1] == '/') {
                    while (*q && *q != '\n') q++;
                    continue;
                }
                if (q[0] == '/' && q[1] == '*') {
                    q += 2;
                    while (*q && !(q[0] == '*' && q[1] == '/')) lines += *q++ == '\n';
                    if (*q) q += 2;
                    continue;
                }
                break;
            }
            if (*q == '"') {
                lx->line += lines;
                p = q;
                lex_text(lx, len + strlen(q));
                continue;
            }
            break;
        }
        lx->text[len] = 0;
        lx->p = p;
        return T_STRING;
    }
    if (*p == '\'') {
        p++;
        while (*p && *p != '\'' && *p != '\n') p += *p == '\\' && p[1] ? 2 : 1;
        if (*p == '\'') p++;
        lx->p = p;
        return T_OTHER;
    }
    lx->p = p + 1;
    if (*p == '(') return T_LPAREN;
    if (*p == ')') return T_RPAREN;
    if (*p == ',') return T_COMMA;
    return T_OTHER;
}

static void scan(const char *file, const char *src) {
    struct lexer lx = {.src = src, .p = src, .line = 1};
    enum tok t = next(&lx);
    while (t != T_EOF) {
        if (t == T_STRING && aflag) {
            add_msg(NULL, lx.text, NULL, nflag ? file : NULL, lx.line, lx.comments, lx.ncomments);
            drop_comments(&lx);
            t = next(&lx);
            continue;
        }
        if (t != T_IDENT) {
            age_comments(&lx);
            t = next(&lx);
            continue;
        }
        struct keyword *kw = NULL;
        for (size_t i = 0; i < nkeywords; i++)
            if (strcmp(keywords[i].name, lx.text) == 0) kw = &keywords[i];
        int line = lx.line;
        size_t keep = lx.ncomments;
        char **saved = lx.comments;
        if (kw) {
            if (keep && line > lx.comment_line + 1) {
                for (size_t i = 0; i < keep; i++) free(saved[i]);
                keep = 0;
            }
            lx.comments = NULL;
            lx.ncomments = 0;
        } else {
            age_comments(&lx);
        }
        t = next(&lx);
        if (!kw || t != T_LPAREN) {
            if (kw) {
                lx.comments = saved;
                lx.ncomments = keep;
            }
            age_comments(&lx);
            continue;
        }
        // arguments at this level: each one string alone, or not a string
        char *args[16] = {0};
        int arg = 1, depth = 1, only_string = 1, any = 0;
        char *cur = NULL;
        t = next(&lx);
        while (t != T_EOF && depth > 0) {
            if (t == T_LPAREN) depth++, only_string = 0;
            else if (t == T_RPAREN) {
                if (--depth == 0) break;
            } else if (t == T_COMMA && depth == 1) {
                if (arg < 16 && only_string && any && cur) args[arg] = cur;
                else free(cur);
                cur = NULL;
                arg++;
                only_string = 1;
                any = 0;
                t = next(&lx);
                continue;
            } else if (t == T_STRING && depth == 1) {
                if (any) only_string = 0;
                free(cur);
                cur = strdup(lx.text);
                any = 1;
                if (aflag) add_msg(NULL, lx.text, NULL, nflag ? file : NULL, lx.line, NULL, 0);
            } else if (t == T_STRING && aflag) {
                add_msg(NULL, lx.text, NULL, nflag ? file : NULL, lx.line, NULL, 0);
                only_string = 0;
            } else {
                only_string = 0;
            }
            if (t == T_IDENT) only_string = 0;
            t = next(&lx);
        }
        if (arg < 16 && only_string && any && cur) args[arg] = cur;
        else free(cur);
        if (kw->id < 16 && args[kw->id] && (!kw->plural || (kw->plural < 16 && args[kw->plural])) &&
            (!kw->ctxt || (kw->ctxt < 16 && args[kw->ctxt]))) {
            add_msg(kw->ctxt ? args[kw->ctxt] : NULL, args[kw->id], kw->plural ? args[kw->plural] : NULL,
                    nflag ? file : NULL, line, saved, keep);
        }
        for (int i = 0; i < 16; i++) free(args[i]);
        for (size_t i = 0; i < keep; i++) free(saved[i]);
        free(saved);
        drop_comments(&lx);
        t = next(&lx);
    }
    drop_comments(&lx);
    free(lx.text);
    free(lx.comments);
}

static char *slurp(const char *path) {
    FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (!f) return NULL;
    size_t len = 0, cap = 65536;
    char *buf = xrealloc(NULL, cap);
    size_t n;
    while ((n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (cap - len < 2) buf = xrealloc(buf, cap *= 2);
    }
    buf[len] = 0;
    if (f != stdin) fclose(f);
    return buf;
}

// ---- reading .po files, for -x and -j ----

static int po_string(const char **pp, char **out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    size_t len = *out ? strlen(*out) : 0;
    *out = xrealloc(*out, len + strlen(p) + 1);
    p++;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            else if (c == 'r') c = '\r';
        }
        (*out)[len++] = c;
    }
    (*out)[len] = 0;
    *pp = p;
    return 1;
}

// calls FN for each entry of a .po file; STRS is the msgstr part as text
static int read_po(const char *path, void (*fn)(char *ctxt, char *id, char *plural, char *strs)) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char *line = NULL, *ctxt = NULL, *id = NULL, *plural = NULL, *strs = NULL, **target = NULL;
    size_t cap = 0, slen = 0;
    int in_str = 0;
    for (int eof = 0; !eof;) {
        ssize_t n = getline(&line, &cap, f);
        if (n < 0) eof = 1;
        const char *p = eof ? "" : line;
        int new_entry = eof || (strncmp(p, "msgid ", 6) == 0 && in_str) || (strncmp(p, "msgctxt", 7) == 0 && in_str);
        if (new_entry && id) {
            fn(ctxt, id, plural, strs ? strs : strdup("msgstr \"\"\n"));
            ctxt = id = plural = strs = NULL;
            slen = 0;
            in_str = 0;
        }
        if (eof) break;
        if (strncmp(p, "msgctxt", 7) == 0) {
            p += 7;
            target = &ctxt;
        } else if (strncmp(p, "msgid_plural", 12) == 0) {
            p += 12;
            target = &plural;
        } else if (strncmp(p, "msgid", 5) == 0) {
            p += 5;
            target = &id;
            if (!id) id = strdup("");
        } else if (strncmp(p, "msgstr", 6) == 0 || (in_str && *p == '"')) {
            in_str = 1;
            strs = xrealloc(strs, slen + (size_t)n + 1);
            memcpy(strs + slen, line, (size_t)n + 1);
            slen += (size_t)n;
            continue;
        } else if (*p != '"') {
            continue;
        }
        if (target && !*target) *target = strdup("");
        if (target) po_string(&p, target);
    }
    free(line);
    fclose(f);
    return 1;
}

static void exclude_entry(char *ctxt, char *id, char *plural, char *strs) {
    excluded = xrealloc(excluded, (nexcluded + 1) * sizeof *excluded);
    excluded[nexcluded++] = id;
    free(ctxt);
    free(plural);
    free(strs);
}

static void join_entry(char *ctxt, char *id, char *plural, char *strs) {
    if (!*id) {
        free(ctxt);
        free(id);
        free(plural);
        free(strs);
        return; // the header is written anew
    }
    add_msg(ctxt, id, plural, NULL, 0, NULL, 0);
    struct msg *m = &msgs[nmsgs - 1];
    for (size_t i = 0; i < nmsgs; i++)
        if (strcmp(msgs[i].id, id) == 0) m = &msgs[i];
    m->strs = strs;
    free(ctxt);
    free(id);
    free(plural);
}

static void put_po_string(FILE *f, const char *kw, const char *s) {
    fprintf(f, "%s \"", kw);
    for (; *s; s++) {
        switch (*s) {
        case '"': fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n':
            fputs("\\n", f);
            if (s[1]) fputs("\"\n\"", f);
            break;
        case '\t': fputs("\\t", f); break;
        case '\r': fputs("\\r", f); break;
        default:
            if ((unsigned char)*s < 0x20) fprintf(f, "\\%03o", (unsigned char)*s);
            else fputc(*s, f);
        }
    }
    fputs("\"\n", f);
}

int main(int argc, char **argv) {
    const char *domain = "messages", *outfile = NULL, *dir = NULL, *filelist = NULL;
    int opt, defaults = 1;
    char **extra_kw = NULL;
    size_t nextra = 0;
    while ((opt = getopt(argc, argv, "ac:d:f:jk::no:p:x:")) != -1) {
        switch (opt) {
        case 'a': aflag = 1; break;
        case 'c': comment_tag = optarg; break;
        case 'd': domain = optarg; break;
        case 'f': filelist = optarg; break;
        case 'j': jflag = 1; break;
        case 'k':
            if (!optarg && optind < argc && argv[optind][0] != '-' && strchr(argv[optind], ':') == NULL &&
                access(argv[optind], F_OK) != 0) {
                optarg = argv[optind++];
            }
            if (!optarg || !*optarg) defaults = 0;
            else {
                extra_kw = xrealloc(extra_kw, (nextra + 1) * sizeof *extra_kw);
                extra_kw[nextra++] = optarg;
            }
            break;
        case 'n': nflag = 1; break;
        case 'o': outfile = optarg; break;
        case 'p': dir = optarg; break;
        case 'x':
            if (!read_po(optarg, exclude_entry)) {
                fprintf(stderr, "xgettext: %s: %s\n", optarg, strerror(errno));
                return 1;
            }
            break;
        default:
            fprintf(stderr, "usage: xgettext [-ajn] [-c tag] [-d domain] [-k keyword[:spec]]... [-o outfile]\n"
                            "                [-p directory] [-x exclude-file] [-f file-list] file...\n");
            return 1;
        }
    }
    if (defaults) {
        static const char *const def[] = {"gettext", "dgettext:2", "dcgettext:2", "ngettext:1,2",
                                          "dngettext:2,3", "dcngettext:2,3", "pgettext:1c,2",
                                          "npgettext:1c,2,3", "gettext_noop", "_", "N_", NULL};
        for (int i = 0; def[i]; i++) add_keyword(def[i]);
    }
    for (size_t i = 0; i < nextra; i++) add_keyword(extra_kw[i]);
    char path[4096];
    const char *base = outfile ? outfile : NULL;
    char defname[512];
    if (!base) {
        snprintf(defname, sizeof defname, "%s.po", domain);
        base = defname;
    }
    if (strcmp(base, "-") == 0) snprintf(path, sizeof path, "-");
    else if (dir && base[0] != '/') snprintf(path, sizeof path, "%s/%s", dir, base);
    else snprintf(path, sizeof path, "%s", base);
    if (jflag && strcmp(path, "-") != 0) read_po(path, join_entry);
    char **files = argv + optind;
    int nfiles = argc - optind;
    if (filelist) {
        char *list = slurp(filelist);
        if (!list) {
            fprintf(stderr, "xgettext: %s: %s\n", filelist, strerror(errno));
            return 1;
        }
        files = NULL;
        nfiles = 0;
        for (char *l = strtok(list, "\n"); l; l = strtok(NULL, "\n")) {
            if (!*l || *l == '#') continue;
            files = xrealloc(files, (size_t)(nfiles + 1) * sizeof *files);
            files[nfiles++] = l;
        }
        files = xrealloc(files, (size_t)(nfiles + argc - optind + 1) * sizeof *files);
        for (int i = optind; i < argc; i++) files[nfiles++] = argv[i];
    }
    if (nfiles == 0) {
        fprintf(stderr, "xgettext: no input files\n");
        return 1;
    }
    int status = 0;
    for (int i = 0; i < nfiles; i++) {
        char *src = slurp(files[i]);
        if (!src) {
            fprintf(stderr, "xgettext: %s: %s\n", files[i], strerror(errno));
            status = 1;
            continue;
        }
        scan(strcmp(files[i], "-") == 0 ? "standard input" : files[i], src);
        free(src);
    }
    FILE *out = strcmp(path, "-") == 0 ? stdout : fopen(path, "w");
    if (!out) {
        fprintf(stderr, "xgettext: %s: %s\n", path, strerror(errno));
        return 1;
    }
    fputs("# SOME DESCRIPTIVE TITLE.\n#, fuzzy\nmsgid \"\"\nmsgstr \"\"\n"
          "\"Content-Type: text/plain; charset=UTF-8\\n\"\n\"Content-Transfer-Encoding: 8bit\\n\"\n",
          out);
    for (size_t i = 0; i < nmsgs; i++) {
        struct msg *m = &msgs[i];
        fputc('\n', out);
        for (size_t k = 0; k < m->ncomments; k++) {
            for (char *c = strtok(m->comments[k], "\n"); c; c = strtok(NULL, "\n")) {
                while (*c == ' ' || *c == '*') c++;
                fprintf(out, "#. %s\n", c);
            }
        }
        if (m->nrefs) {
            fputs("#:", out);
            for (size_t k = 0; k < m->nrefs; k++) fprintf(out, " %s", m->refs[k]);
            fputc('\n', out);
        }
        if (m->cformat) fputs("#, c-format\n", out);
        if (m->ctxt) put_po_string(out, "msgctxt", m->ctxt);
        put_po_string(out, "msgid", m->id);
        if (m->plural) put_po_string(out, "msgid_plural", m->plural);
        if (m->strs) fputs(m->strs, out);
        else if (m->plural) fputs("msgstr[0] \"\"\nmsgstr[1] \"\"\n", out);
        else fputs("msgstr \"\"\n", out);
    }
    if (out != stdout ? fclose(out) != 0 : fflush(out) != 0) {
        fprintf(stderr, "xgettext: %s: %s\n", path, strerror(errno));
        return 1;
    }
    return status;
}
