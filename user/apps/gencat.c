// FILE: user/apps/gencat.c
// gencat: build a message catalog for catopen() and catgets()
//
// usage: gencat catfile msgfile...
// A msgfile of "-" is read from standard input. If catfile exists, its messages are kept, and
// those of the msgfiles replace or add to them. The source format is POSIX's: "$set n",
// "$delset n", "$quote c", "$ comment", and "n text" lines, where a message without text deletes
// it, a line ending in a backslash continues on the next, and text may hold the escapes
// \n \t \v \b \r \f \\ and \ddd.
//
// The catalog is the format that musl reads, in big-endian words: a header (magic 0xff88ff89,
// number of sets, size of what follows, offset of the messages, offset of the strings), then the
// sets (id, number of messages, index of the first message), the messages (id, length, offset of
// the string), and the strings, each ending in a zero byte. Sets and messages are sorted by id.

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NL_SETD 1

struct msg {
    int set, id;
    char *text;
};

static struct msg *msgs;
static size_t nmsgs, cap;
static const char *prog = "gencat";

static void die(const char *what, const char *detail)
{
    fprintf(stderr, "%s: %s%s%s\n", prog, what, detail ? ": " : "", detail ? detail : "");
    exit(1);
}

static void remove_msg(int set, int id)
{
    for (size_t i = 0; i < nmsgs; i++) {
        if (msgs[i].set == set && (id < 0 || msgs[i].id == id)) {
            free(msgs[i].text);
            msgs[i--] = msgs[--nmsgs];
        }
    }
}

static void put_msg(int set, int id, char *text)
{
    remove_msg(set, id);
    if (nmsgs == cap) {
        cap = cap ? cap * 2 : 64;
        msgs = realloc(msgs, cap * sizeof *msgs);
        if (!msgs) {
            die("out of memory", NULL);
        }
    }
    msgs[nmsgs++] = (struct msg){set, id, text};
}

static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(FILE *f, uint32_t v)
{
    unsigned char b[4] = {v >> 24, v >> 16, v >> 8, v};
    fwrite(b, 1, 4, f);
}

// The messages of an existing catalog, if there is one
static void load_catalog(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }
    unsigned char *buf = NULL;
    size_t len = 0, room = 0, n;
    do {
        if (len == room) {
            room = room ? room * 2 : 4096;
            buf = realloc(buf, room);
            if (!buf) {
                die("out of memory", NULL);
            }
        }
        n = fread(buf + len, 1, room - len, f);
        len += n;
    } while (n > 0);
    fclose(f);
    if (len == 0) {
        free(buf);
        return; // An empty file has no messages yet
    }
    if (len < 20 || get32(buf) != 0xff88ff89 || 20 + (size_t)get32(buf + 8) != len) {
        die("not a message catalog", path);
    }
    uint32_t nsets = get32(buf + 4);
    const unsigned char *sets = buf + 20, *ms = buf + 20 + get32(buf + 12);
    const unsigned char *strs = buf + 20 + get32(buf + 16);
    for (uint32_t s = 0; s < nsets; s++) {
        const unsigned char *set = sets + 12 * s;
        for (uint32_t m = 0; m < get32(set + 4); m++) {
            const unsigned char *msg = ms + 12 * (get32(set + 8) + m);
            put_msg((int)get32(set), (int)get32(msg), strdup((const char *)strs + get32(msg + 8)));
        }
    }
    free(buf);
}

// One logical line, with continuations joined; NULL at the end of the file
static char *read_line(FILE *f)
{
    char *line = NULL;
    size_t len = 0, room = 0;
    int c;
    for (;;) {
        c = getc(f);
        if (c == EOF && len == 0) {
            free(line);
            return NULL;
        }
        if (len + 2 > room) {
            room = room ? room * 2 : 256;
            line = realloc(line, room);
            if (!line) {
                die("out of memory", NULL);
            }
        }
        if (c == EOF || c == '\n') {
            // An odd number of backslashes at the end continues the line
            size_t bs = 0;
            while (bs < len && line[len - 1 - bs] == '\\') {
                bs++;
            }
            if (c == '\n' && bs % 2 == 1) {
                len--;
                continue;
            }
            line[len] = 0;
            return line;
        }
        line[len++] = (char)c;
    }
}

static char *parse_text(const char *p, int quote)
{
    char *out = malloc(strlen(p) + 1), *o = out;
    if (!out) {
        die("out of memory", NULL);
    }
    size_t n = strlen(p);
    if (quote && n >= 1 && p[0] == quote) {
        p++;
        n--;
        if (n >= 1 && p[n - 1] == quote) {
            n--;
        }
    }
    const char *end = p + n;
    while (p < end) {
        if (*p != '\\' || p + 1 >= end) {
            *o++ = *p++;
            continue;
        }
        p++;
        switch (*p) {
        case 'n': *o++ = '\n'; p++; break;
        case 't': *o++ = '\t'; p++; break;
        case 'v': *o++ = '\v'; p++; break;
        case 'b': *o++ = '\b'; p++; break;
        case 'r': *o++ = '\r'; p++; break;
        case 'f': *o++ = '\f'; p++; break;
        case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
            int v = 0;
            for (int i = 0; i < 3 && p < end && *p >= '0' && *p <= '7'; i++) {
                v = v * 8 + (*p++ - '0');
            }
            *o++ = (char)v;
            break;
        }
        default:
            *o++ = *p++; // \\, the quote character, or anything else stands for itself
            break;
        }
    }
    *o = 0;
    return out;
}

static int parse_number(const char **p, const char *file)
{
    char *end;
    errno = 0;
    long v = strtol(*p, &end, 10);
    if (end == *p || errno || v < 1 || v > INT_MAX) {
        die("bad number", file);
    }
    *p = end;
    return (int)v;
}

static void read_source(const char *path)
{
    FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "r");
    if (!f) {
        die(strerror(errno), path);
    }
    int set = NL_SETD, quote = 0;
    char *line;
    while ((line = read_line(f)) != NULL) {
        const char *p = line;
        if (*p == '$') {
            p++;
            if (strncmp(p, "set", 3) == 0 && (p[3] == ' ' || p[3] == '\t')) {
                p += 3;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }
                set = parse_number(&p, path);
            } else if (strncmp(p, "delset", 6) == 0 && (p[6] == ' ' || p[6] == '\t')) {
                p += 6;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }
                remove_msg(parse_number(&p, path), -1);
            } else if (strncmp(p, "quote", 5) == 0) {
                p += 5;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }
                quote = (unsigned char)*p;
            }
            // Anything else after a $ is a comment
        } else if (*p >= '0' && *p <= '9') {
            int id = parse_number(&p, path);
            if (*p == 0) {
                remove_msg(set, id);
            } else if (*p == ' ' || *p == '\t') {
                put_msg(set, id, parse_text(p + 1, quote));
            } else {
                die("bad message line", path);
            }
        }
        // Blank lines and anything else are ignored
        free(line);
    }
    if (f != stdin) {
        fclose(f);
    }
}

static int by_id(const void *a, const void *b)
{
    const struct msg *x = a, *y = b;
    return x->set != y->set ? (x->set < y->set ? -1 : 1) : x->id != y->id ? (x->id < y->id ? -1 : 1) : 0;
}

static void write_catalog(const char *path)
{
    qsort(msgs, nmsgs, sizeof *msgs, by_id);
    uint32_t nsets = 0, strbytes = 0;
    for (size_t i = 0; i < nmsgs; i++) {
        nsets += i == 0 || msgs[i].set != msgs[i - 1].set;
        strbytes += (uint32_t)strlen(msgs[i].text) + 1;
    }
    uint32_t msg_off = 12 * nsets, str_off = msg_off + 12 * (uint32_t)nmsgs;
    FILE *f = fopen(path, "wb");
    if (!f) {
        die(strerror(errno), path);
    }
    put32(f, 0xff88ff89);
    put32(f, nsets);
    put32(f, str_off + strbytes);
    put32(f, msg_off);
    put32(f, str_off);
    for (size_t i = 0; i < nmsgs;) {
        size_t j = i;
        while (j < nmsgs && msgs[j].set == msgs[i].set) {
            j++;
        }
        put32(f, (uint32_t)msgs[i].set);
        put32(f, (uint32_t)(j - i));
        put32(f, (uint32_t)i);
        i = j;
    }
    uint32_t off = 0;
    for (size_t i = 0; i < nmsgs; i++) {
        uint32_t len = (uint32_t)strlen(msgs[i].text);
        put32(f, (uint32_t)msgs[i].id);
        put32(f, len);
        put32(f, off);
        off += len + 1;
    }
    for (size_t i = 0; i < nmsgs; i++) {
        fwrite(msgs[i].text, 1, strlen(msgs[i].text) + 1, f);
    }
    if (fclose(f) != 0) {
        die(strerror(errno), path);
    }
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s catfile msgfile...\n", prog);
        return 1;
    }
    load_catalog(argv[1]);
    for (int i = 2; i < argc; i++) {
        read_source(argv[i]);
    }
    write_catalog(argv[1]);
    return 0;
}
