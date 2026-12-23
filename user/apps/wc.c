// FILE: user/apps/wc.c
// Word, line, and byte count utility (/bin/wc) linked against RV64 musl libc

#include <ctype.h>
#include <stdio.h>

static void count_stream(FILE *fp, const char *label)
{
    unsigned long lines = 0;
    unsigned long words = 0;
    unsigned long bytes = 0;
    int in_word = 0;
    int ch;

    while ((ch = fgetc(fp)) != EOF) {
        bytes++;
        if (ch == '\n') {
            lines++;
        }
        if (isspace((unsigned char)ch)) {
            in_word = 0;
        } else if (!in_word) {
            in_word = 1;
            words++;
        }
    }

    if (label) {
        printf("%lu %lu %lu %s\n", lines, words, bytes, label);
    } else {
        printf("%lu %lu %lu\n", lines, words, bytes);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        count_stream(stdin, NULL);
        return 0;
    }

    int status = 0;
    for (int i = 1; i < argc; i++) {
        FILE *fp = fopen(argv[i], "r");
        if (!fp) {
            fprintf(stderr, "wc: cannot open '%s'\n", argv[i]);
            status = 1;
            continue;
        }
        count_stream(fp, argv[i]);
        fclose(fp);
    }
    return status;
}
