// FILE: user/apps/posix/what.c
// what: identify SCCS files (POSIX)
//
// usage: what [-s] file...
// Prints, under each file's name, every string that follows "@(#)", up to the first '"', '>',
// newline, backslash, or NUL. With -s, stops at the first string in each file. Exits 0 when
// any string was found, 1 when none was, and 2 when a file could not be read.

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int sflag, found;

static void what(FILE *f, const char *name) {
    static const char pat[] = "@(#)";
    int state = 0, c;
    printf("%s:\n", name);
    while ((c = getc(f)) != EOF) {
        if (c == pat[state]) {
            if (++state < 4) continue;
            state = 0;
            putchar('\t');
            while ((c = getc(f)) != EOF && c != '"' && c != '>' && c != '\n' && c != '\\' && c != 0)
                putchar(c);
            putchar('\n');
            found = 1;
            if (sflag) return;
            if (c == EOF) return;
        } else {
            state = c == '@' ? 1 : 0;
        }
    }
}

int main(int argc, char **argv) {
    int opt, status = 0;
    while ((opt = getopt(argc, argv, "s")) != -1) {
        if (opt == 's') sflag = 1;
        else {
            fprintf(stderr, "usage: what [-s] file...\n");
            return 2;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: what [-s] file...\n");
        return 2;
    }
    for (int i = optind; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) {
            perror(argv[i]);
            status = 2;
            continue;
        }
        what(f, argv[i]);
        fclose(f);
    }
    if (status) return status;
    return found ? 0 : 1;
}
