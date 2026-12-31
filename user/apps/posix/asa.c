// FILE: user/apps/posix/asa.c
// asa: interpret carriage-control characters (POSIX)
//
// usage: asa [file...]
// The first character of each line says what comes before the rest of it: a space a newline
// (nothing on the first line), '0' two newlines (one on the first line), '1' a form feed, and
// '+' a carriage return, so that the line overprints the one before. Any other first character
// counts as a space. The output ends in a newline.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int first = 1;

static void asa(FILE *f) {
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) > 0) {
        if (line[n - 1] == '\n') line[--n] = 0;
        char c = n > 0 ? line[0] : ' ';
        if (first) {
            if (c == '0') putchar('\n');
            else if (c == '1') putchar('\f');
            first = 0;
        } else if (c == '+') {
            putchar('\r');
        } else if (c == '0') {
            fputs("\n\n", stdout);
        } else if (c == '1') {
            fputs("\n\f", stdout);
        } else {
            putchar('\n');
        }
        if (n > 1) fwrite(line + 1, 1, (size_t)n - 1, stdout);
    }
    free(line);
}

int main(int argc, char **argv) {
    int status = 0;
    int i = 1;
    if (i < argc && strcmp(argv[i], "--") == 0) i++;
    if (i >= argc) {
        asa(stdin);
    } else {
        for (; i < argc; i++) {
            FILE *f = strcmp(argv[i], "-") == 0 ? stdin : fopen(argv[i], "r");
            if (!f) {
                perror(argv[i]);
                status = 1;
                continue;
            }
            asa(f);
            if (f != stdin) fclose(f);
        }
    }
    if (!first) putchar('\n');
    if (fflush(stdout) != 0) return 1;
    return status;
}
