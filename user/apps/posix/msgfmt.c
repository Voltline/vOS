// FILE: user/apps/posix/msgfmt.c
// msgfmt: create message catalogs (POSIX)
//
// usage: msgfmt [-cfv] [-D directory] [-o outfile] pofile...
// Compiles portable object files (.po) into a message catalog (.mo) for gettext(): to outfile,
// or else to messages.mo, or to domain.mo for the messages after a 'domain "name"' line. Each
// entry is an optional msgctxt, a msgid, an optional msgid_plural, and msgstr (msgstr[n] for
// plurals), each string continued by further quoted strings on the lines after it. Entries
// without a translation are left out, and so are those marked fuzzy unless -f. -c checks each
// translation against its msgid: the same newline at the start and the end, and, for entries
// marked c-format, the same printf conversions. -D looks for the pofiles in a directory, and
// -v reports the numbers of translated, fuzzy, and untranslated messages.

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct entry {
    char *key; // msgctxt EOT msgid, with NUL msgid_plural
    size_t keylen;
    char *value; // msgstr, or msgstr[0] NUL msgstr[1] ...
    size_t valuelen;
};

struct domain {
    char *name;
    struct entry *entries;
    size_t n, cap;
};

static struct domain *domains;
static size_t ndomains;
static int cflag, fflag, vflag, errors;
static unsigned long translated, fuzzy, untranslated;
static const char *outfile, *search_dir;

static void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) {
        fprintf(stderr, "msgfmt: out of memory\n");
        exit(2);
    }
    return p;
}

static struct domain *get_domain(const char *name) {
    for (size_t i = 0; i < ndomains; i++)
        if (strcmp(domains[i].name, name) == 0) return &domains[i];
    domains = xrealloc(domains, (ndomains + 1) * sizeof *domains);
    struct domain *d = &domains[ndomains++];
    memset(d, 0, sizeof *d);
    d->name = strdup(name);
    return d;
}

// a growing byte buffer
struct buf {
    char *p;
    size_t len, cap;
};

static void buf_add(struct buf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) b->p = xrealloc(b->p, b->cap = (b->len + n + 1) * 2);
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

// append the C string literal at *P (which starts at '"') to B
static int read_string(const char **pp, struct buf *b) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    while (*p && *p != '"') {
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
            case 'x': {
                int v = 0;
                while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                    v = v * 16 + (*p <= '9' ? *p - '0' : (*p | 0x20) - 'a' + 10);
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
                } else if (!c) {
                    return 0;
                }
            }
        }
        buf_add(b, &c, 1);
    }
    if (*p != '"') return 0;
    *pp = p + 1;
    return 1;
}

// the printf conversions of S, as a string of conversion letters with their %n$ positions
static void conversions(const char *s, struct buf *out) {
    out->len = 0;
    buf_add(out, "", 0);
    for (; *s; s++) {
        if (*s != '%') continue;
        s++;
        if (*s == '%') continue;
        const char *start = s;
        while (*s && !strchr("diouxXeEfFgGaAcspnCS", *s)) s++;
        if (!*s) break;
        // keep a positional "n$" and the letter
        const char *dollar = memchr(start, '$', (size_t)(s - start));
        if (dollar) buf_add(out, start, (size_t)(dollar - start + 1));
        char c = *s == 'i' ? 'd' : *s;
        buf_add(out, &c, 1);
        buf_add(out, " ", 1);
    }
}

static void check_entry(const char *file, int line, int cformat, const char *id, const char *str) {
    if (!*str || !*id) return;
    size_t il = strlen(id), sl = strlen(str);
    if ((id[0] == '\n') != (str[0] == '\n')) {
        fprintf(stderr, "msgfmt: %s:%d: msgid and msgstr do not both begin with a newline\n", file, line);
        errors++;
    }
    if ((id[il - 1] == '\n') != (str[sl - 1] == '\n')) {
        fprintf(stderr, "msgfmt: %s:%d: msgid and msgstr do not both end with a newline\n", file, line);
        errors++;
    }
    if (cformat) {
        struct buf a = {0}, b = {0};
        conversions(id, &a);
        conversions(str, &b);
        if (strcmp(a.p, b.p) != 0) {
            fprintf(stderr, "msgfmt: %s:%d: format conversions of msgstr do not match msgid\n", file, line);
            errors++;
        }
        free(a.p);
        free(b.p);
    }
}

static void add_entry(struct domain *d, struct buf *key, struct buf *val) {
    for (size_t i = 0; i < d->n; i++)
        if (d->entries[i].keylen == key->len && memcmp(d->entries[i].key, key->p, key->len) == 0) {
            free(d->entries[i].value);
            d->entries[i].value = xrealloc(NULL, val->len + 1);
            memcpy(d->entries[i].value, val->p, val->len + 1);
            d->entries[i].valuelen = val->len;
            return;
        }
    if (d->n == d->cap) d->entries = xrealloc(d->entries, (d->cap = d->cap * 2 + 32) * sizeof *d->entries);
    struct entry *e = &d->entries[d->n++];
    e->key = xrealloc(NULL, key->len + 1);
    memcpy(e->key, key->p, key->len + 1);
    e->keylen = key->len;
    e->value = xrealloc(NULL, val->len + 1);
    memcpy(e->value, val->p, val->len + 1);
    e->valuelen = val->len;
}

enum field { NONE, CTXT, ID, PLURAL, STR };

static void parse(const char *file, FILE *f) {
    struct domain *d = get_domain("messages");
    struct buf ctxt = {0}, id = {0}, plural = {0}, strs[16] = {{0}};
    int have_ctxt = 0, have_id = 0, have_plural = 0, nstr = 0, is_fuzzy = 0, is_cformat = 0;
    int pending_fuzzy = 0, pending_cformat = 0, entry_line = 0;
    enum field cur = NONE;
    int curstr = 0;
    char *line = NULL;
    size_t cap = 0;
    int lineno = 0;
    for (int eof = 0; !eof;) {
        ssize_t n = getline(&line, &cap, f);
        if (n < 0) eof = 1;
        else lineno++;
        const char *p = eof ? "" : line;
        while (*p == ' ' || *p == '\t') p++;
        int starts_entry = eof || strncmp(p, "msgctxt", 7) == 0 ||
                           (strncmp(p, "msgid", 5) == 0 && strncmp(p, "msgid_plural", 12) != 0 && cur != CTXT) ||
                           strncmp(p, "domain", 6) == 0;
        if (starts_entry && have_id) {
            // finish the entry before
            int empty = 1;
            for (int i = 0; i < nstr; i++)
                if (strs[i].len) empty = 0;
            int header = id.len == 0 && !have_ctxt;
            if (empty) {
                if (!header) untranslated++;
            } else if (is_fuzzy && !fflag && !header) {
                fuzzy++;
            } else {
                if (!header) translated++;
                struct buf key = {0}, val = {0};
                if (have_ctxt) {
                    buf_add(&key, ctxt.p ? ctxt.p : "", ctxt.len);
                    buf_add(&key, "\4", 1);
                }
                buf_add(&key, id.p ? id.p : "", id.len);
                if (have_plural) {
                    buf_add(&key, "", 0);
                    key.len++;
                    buf_add(&key, plural.p ? plural.p : "", plural.len);
                }
                for (int i = 0; i < nstr; i++) {
                    if (i) {
                        buf_add(&val, "", 0);
                        val.len++;
                    }
                    buf_add(&val, strs[i].p ? strs[i].p : "", strs[i].len);
                }
                if (!val.p) buf_add(&val, "", 0);
                if (!key.p) buf_add(&key, "", 0);
                if (cflag)
                    for (int i = 0; i < nstr; i++)
                        check_entry(file, entry_line, is_cformat, i ? (plural.p ? plural.p : "") : (id.p ? id.p : ""),
                                    strs[i].p ? strs[i].p : "");
                add_entry(d, &key, &val);
                free(key.p);
                free(val.p);
            }
            ctxt.len = id.len = plural.len = 0;
            for (int i = 0; i < 16; i++) strs[i].len = 0;
            have_ctxt = have_id = have_plural = nstr = 0;
            cur = NONE;
        }
        if (eof) break;
        if (*p == '#') {
            if (p[1] == ',') {
                if (strstr(p, "fuzzy")) pending_fuzzy = 1;
                if (strstr(p, "c-format") && !strstr(p, "no-c-format")) pending_cformat = 1;
            }
            continue;
        }
        if (*p == '\n' || !*p) continue;
        struct buf *target = NULL;
        if (strncmp(p, "domain", 6) == 0) {
            p += 6;
            while (*p == ' ' || *p == '\t') p++;
            struct buf name = {0};
            if (!read_string(&p, &name)) {
                fprintf(stderr, "msgfmt: %s:%d: invalid domain directive\n", file, lineno);
                errors++;
                continue;
            }
            d = get_domain(name.p ? name.p : "messages");
            free(name.p);
            continue;
        } else if (strncmp(p, "msgctxt", 7) == 0) {
            p += 7;
            cur = CTXT;
            have_ctxt = 1;
            target = &ctxt;
            is_fuzzy = pending_fuzzy;
            is_cformat = pending_cformat;
            pending_fuzzy = pending_cformat = 0;
            entry_line = lineno;
        } else if (strncmp(p, "msgid_plural", 12) == 0) {
            p += 12;
            cur = PLURAL;
            have_plural = 1;
            target = &plural;
        } else if (strncmp(p, "msgid", 5) == 0) {
            p += 5;
            if (cur != CTXT) {
                is_fuzzy = pending_fuzzy;
                is_cformat = pending_cformat;
                pending_fuzzy = pending_cformat = 0;
                entry_line = lineno;
            }
            cur = ID;
            have_id = 1;
            target = &id;
        } else if (strncmp(p, "msgstr", 6) == 0) {
            p += 6;
            int idx = 0;
            if (*p == '[') {
                idx = atoi(p + 1);
                p = strchr(p, ']');
                if (!p || idx < 0 || idx > 15) {
                    fprintf(stderr, "msgfmt: %s:%d: invalid msgstr index\n", file, lineno);
                    errors++;
                    continue;
                }
                p++;
            }
            cur = STR;
            curstr = idx;
            if (idx + 1 > nstr) nstr = idx + 1;
            target = &strs[idx];
        } else if (*p == '"') {
            target = cur == CTXT ? &ctxt : cur == ID ? &id : cur == PLURAL ? &plural : cur == STR ? &strs[curstr] : NULL;
            if (!target) {
                fprintf(stderr, "msgfmt: %s:%d: string without a keyword\n", file, lineno);
                errors++;
                continue;
            }
        } else {
            fprintf(stderr, "msgfmt: %s:%d: syntax error\n", file, lineno);
            errors++;
            continue;
        }
        while (*p == ' ' || *p == '\t') p++;
        if (!read_string(&p, target)) {
            fprintf(stderr, "msgfmt: %s:%d: invalid string\n", file, lineno);
            errors++;
            continue;
        }
        if (!target->p) buf_add(target, "", 0);
    }
    free(line);
}

static int cmp_entry(const void *a, const void *b) {
    const struct entry *x = a, *y = b;
    size_t n = x->keylen < y->keylen ? x->keylen : y->keylen;
    int c = memcmp(x->key, y->key, n);
    if (c) return c;
    return x->keylen < y->keylen ? -1 : x->keylen > y->keylen;
}

static void put32(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }

static int write_mo(const char *path, struct domain *d) {
    qsort(d->entries, d->n, sizeof *d->entries, cmp_entry);
    FILE *f = strcmp(path, "-") == 0 ? stdout : fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "msgfmt: %s: %s\n", path, strerror(errno));
        return 0;
    }
    uint32_t n = (uint32_t)d->n, orig = 28, trans = orig + 8 * n, data = trans + 8 * n;
    put32(f, 0x950412de);
    put32(f, 0);
    put32(f, n);
    put32(f, orig);
    put32(f, trans);
    put32(f, 0);
    put32(f, data);
    uint32_t off = data;
    for (size_t i = 0; i < d->n; i++) {
        put32(f, (uint32_t)d->entries[i].keylen);
        put32(f, off);
        off += (uint32_t)d->entries[i].keylen + 1;
    }
    for (size_t i = 0; i < d->n; i++) {
        put32(f, (uint32_t)d->entries[i].valuelen);
        put32(f, off);
        off += (uint32_t)d->entries[i].valuelen + 1;
    }
    for (size_t i = 0; i < d->n; i++) fwrite(d->entries[i].key, 1, d->entries[i].keylen + 1, f);
    for (size_t i = 0; i < d->n; i++) fwrite(d->entries[i].value, 1, d->entries[i].valuelen + 1, f);
    if (f != stdout ? fclose(f) != 0 : fflush(f) != 0) {
        fprintf(stderr, "msgfmt: %s: %s\n", path, strerror(errno));
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "cfvD:o:")) != -1) {
        switch (opt) {
        case 'c': cflag = 1; break;
        case 'f': fflag = 1; break;
        case 'v': vflag = 1; break;
        case 'D': search_dir = optarg; break;
        case 'o': outfile = optarg; break;
        default:
            fprintf(stderr, "usage: msgfmt [-cfv] [-D directory] [-o outfile] pofile...\n");
            return 2;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: msgfmt [-cfv] [-D directory] [-o outfile] pofile...\n");
        return 2;
    }
    for (int i = optind; i < argc; i++) {
        FILE *f;
        char path[4096];
        if (strcmp(argv[i], "-") == 0) {
            f = stdin;
        } else {
            snprintf(path, sizeof path, "%s%s%s", search_dir && argv[i][0] != '/' ? search_dir : "",
                     search_dir && argv[i][0] != '/' ? "/" : "", argv[i]);
            f = fopen(path, "r");
            if (!f) {
                fprintf(stderr, "msgfmt: %s: %s\n", path, strerror(errno));
                return 2;
            }
        }
        parse(argv[i], f);
        if (f != stdin) fclose(f);
    }
    if (errors) {
        fprintf(stderr, "msgfmt: %d error%s, no catalog written\n", errors, errors == 1 ? "" : "s");
        return 1;
    }
    int ok = 1;
    for (size_t i = 0; i < ndomains; i++) {
        struct domain *d = &domains[i];
        if (d->n == 0 && (strcmp(d->name, "messages") == 0 && ndomains > 1)) continue;
        char path[4096];
        if (outfile) snprintf(path, sizeof path, "%s", outfile);
        else snprintf(path, sizeof path, "%s.mo", d->name);
        ok &= write_mo(path, d);
        if (outfile) break;
    }
    if (vflag)
        fprintf(stderr, "%lu translated message%s, %lu fuzzy translation%s, %lu untranslated message%s.\n", translated,
                translated == 1 ? "" : "s", fuzzy, fuzzy == 1 ? "" : "s", untranslated, untranslated == 1 ? "" : "s");
    return ok ? 0 : 2;
}
