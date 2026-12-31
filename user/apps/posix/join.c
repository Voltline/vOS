// FILE: user/apps/posix/join.c
// join: relational database operator (POSIX)
//
// usage: join [-a 1|2] [-v 1|2] [-e string] [-o list] [-t char] [-1 field] [-2 field] file1 file2
// Joins the lines of two files sorted on their join fields (field 1 unless -1 or -2 say
// otherwise). Without -t, fields are separated by runs of blanks, leading blanks are ignored,
// and output fields are separated by one space; with -t, every occurrence of the character
// separates fields and also separates the output. Each pair of lines with equal join fields
// gives one output line: by default the join field, then the other fields of file1, then those
// of file2; -o names the fields instead, as 0 (the join field) or N.M (field M of file N),
// separated by commas or blanks, with -e's string in place of a field that is missing. -a adds
// the lines of a file that pair with nothing, -v prints only those. One file may be "-".

#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct line {
    char *text;
    char **fields;
    size_t nfields;
};

struct input {
    FILE *f;
    const char *name;
    size_t key;      // index of the join field
    struct line *group;
    size_t ngroup, capgroup;
    struct line next; // the first line after the group
    int has_next;
};

static int tab = -1; // -t character, -1 for blanks
static int aflag[3], vflag[3];
static const char *empty;
static struct { int file, field; } *olist;
static size_t nolist;
static int ohave;

static void die(const char *msg) {
    fprintf(stderr, "join: %s\n", msg);
    exit(2);
}

static void *xrealloc(void *p, size_t n) {
    p = realloc(p, n);
    if (!p) die("out of memory");
    return p;
}

static void split(struct line *l) {
    size_t cap = 8;
    l->fields = xrealloc(NULL, cap * sizeof *l->fields);
    l->nfields = 0;
    char *p = l->text;
    if (tab < 0) {
        for (;;) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            if (l->nfields == cap) l->fields = xrealloc(l->fields, (cap *= 2) * sizeof *l->fields);
            l->fields[l->nfields++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = 0;
        }
    } else {
        for (;;) {
            if (l->nfields == cap) l->fields = xrealloc(l->fields, (cap *= 2) * sizeof *l->fields);
            l->fields[l->nfields++] = p;
            char *q = strchr(p, tab);
            if (!q) break;
            *q = 0;
            p = q + 1;
        }
    }
}

static int read_line(struct input *in, struct line *l) {
    char *buf = NULL;
    size_t cap = 0;
    ssize_t n = getline(&buf, &cap, in->f);
    if (n < 0) {
        free(buf);
        return 0;
    }
    if (n > 0 && buf[n - 1] == '\n') buf[n - 1] = 0;
    l->text = buf;
    split(l);
    return 1;
}

static void free_line(struct line *l) {
    free(l->text);
    free(l->fields);
}

static const char *key_of(struct input *in, struct line *l) {
    return in->key < l->nfields ? l->fields[in->key] : "";
}

// read the next group of lines with equal join fields
static int read_group(struct input *in) {
    for (size_t i = 0; i < in->ngroup; i++) free_line(&in->group[i]);
    in->ngroup = 0;
    if (!in->has_next) return 0;
    do {
        if (in->ngroup == in->capgroup)
            in->group = xrealloc(in->group, (in->capgroup = in->capgroup * 2 + 4) * sizeof *in->group);
        in->group[in->ngroup++] = in->next;
        in->has_next = read_line(in, &in->next);
    } while (in->has_next && strcoll(key_of(in, &in->next), key_of(in, &in->group[0])) == 0);
    return 1;
}

static int first_field;

static void put_field(const char *s) {
    if (!first_field) putchar(tab < 0 ? ' ' : tab);
    first_field = 0;
    fputs(s, stdout);
}

static void output(struct input *in1, struct line *l1, struct input *in2, struct line *l2) {
    first_field = 1;
    if (ohave) {
        for (size_t i = 0; i < nolist; i++) {
            const char *s = NULL;
            if (olist[i].file == 0) {
                if (l1) s = key_of(in1, l1);
                else s = key_of(in2, l2);
            } else {
                struct line *l = olist[i].file == 1 ? l1 : l2;
                size_t f = (size_t)olist[i].field - 1;
                if (l && f < l->nfields) s = l->fields[f];
            }
            put_field(s ? s : (empty ? empty : ""));
        }
    } else {
        put_field(l1 ? key_of(in1, l1) : key_of(in2, l2));
        if (l1)
            for (size_t f = 0; f < l1->nfields; f++)
                if (f != in1->key) put_field(l1->fields[f]);
        if (l2)
            for (size_t f = 0; f < l2->nfields; f++)
                if (f != in2->key) put_field(l2->fields[f]);
    }
    putchar('\n');
}

static void add_olist(char *spec) {
    for (char *tok = strtok(spec, ", \t"); tok; tok = strtok(NULL, ", \t")) {
        olist = xrealloc(olist, (nolist + 1) * sizeof *olist);
        if (strcmp(tok, "0") == 0) {
            olist[nolist].file = 0;
            olist[nolist].field = 0;
        } else {
            char *end;
            if ((tok[0] != '1' && tok[0] != '2') || tok[1] != '.') die("invalid field in -o list");
            long m = strtol(tok + 2, &end, 10);
            if (*end || m < 1) die("invalid field in -o list");
            olist[nolist].file = tok[0] - '0';
            olist[nolist].field = (int)m;
        }
        nolist++;
    }
    ohave = 1;
}

static long field_num(const char *s) {
    char *end;
    long v = strtol(s, &end, 10);
    if (*end || v < 1) die("invalid field number");
    return v;
}

static FILE *open_in(const char *name) {
    if (strcmp(name, "-") == 0) return stdin;
    FILE *f = fopen(name, "r");
    if (!f) {
        fprintf(stderr, "join: %s: %s\n", name, strerror(errno));
        exit(2);
    }
    return f;
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    struct input in[2] = {0};
    int opt;
    while ((opt = getopt(argc, argv, "a:v:e:o:t:1:2:")) != -1) {
        switch (opt) {
        case 'a':
        case 'v':
            if (strcmp(optarg, "1") && strcmp(optarg, "2")) die("file number must be 1 or 2");
            (opt == 'a' ? aflag : vflag)[optarg[0] - '0'] = 1;
            break;
        case 'e': empty = optarg; break;
        case 'o': add_olist(optarg); break;
        case 't':
            if (strlen(optarg) != 1) die("-t takes one character");
            tab = (unsigned char)optarg[0];
            break;
        case '1': in[0].key = (size_t)field_num(optarg) - 1; break;
        case '2': in[1].key = (size_t)field_num(optarg) - 1; break;
        default:
            fprintf(stderr, "usage: join [-a 1|2] [-v 1|2] [-e string] [-o list] [-t char] [-1 field] [-2 field] "
                            "file1 file2\n");
            return 2;
        }
    }
    // -o may be followed by more list items as separate arguments: "-o 1.1 2.2 file1 file2"
    while (ohave && argc - optind > 2) {
        char *a = argv[optind];
        if (!((a[0] == '0' && a[1] == 0) || ((a[0] == '1' || a[0] == '2') && a[1] == '.'))) break;
        add_olist(a);
        optind++;
    }
    if (argc - optind != 2) die("two files are needed");
    if (strcmp(argv[optind], "-") == 0 && strcmp(argv[optind + 1], "-") == 0) die("only one file may be standard input");
    for (int i = 0; i < 2; i++) {
        in[i].name = argv[optind + i];
        in[i].f = open_in(in[i].name);
        in[i].has_next = read_line(&in[i], &in[i].next);
    }
    int more1 = read_group(&in[0]), more2 = read_group(&in[1]);
    int print_pairs = !vflag[1] && !vflag[2];
    while (more1 || more2) {
        int c;
        if (!more1) c = 1;
        else if (!more2) c = -1;
        else c = strcoll(key_of(&in[0], &in[0].group[0]), key_of(&in[1], &in[1].group[0]));
        if (c < 0) {
            if (aflag[1] || vflag[1])
                for (size_t i = 0; i < in[0].ngroup; i++) output(&in[0], &in[0].group[i], &in[1], NULL);
            more1 = read_group(&in[0]);
        } else if (c > 0) {
            if (aflag[2] || vflag[2])
                for (size_t i = 0; i < in[1].ngroup; i++) output(&in[0], NULL, &in[1], &in[1].group[i]);
            more2 = read_group(&in[1]);
        } else {
            if (print_pairs)
                for (size_t i = 0; i < in[0].ngroup; i++)
                    for (size_t j = 0; j < in[1].ngroup; j++)
                        output(&in[0], &in[0].group[i], &in[1], &in[1].group[j]);
            more1 = read_group(&in[0]);
            more2 = read_group(&in[1]);
        }
    }
    if (fflush(stdout) != 0) return 2;
    return 0;
}
