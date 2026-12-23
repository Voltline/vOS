// FILE: user/apps/grep.c
// Substring line filter utility (/bin/grep) linked against RV64 musl libc

#include <stdio.h>
#include <string.h>

static int grep_stream(FILE *fp, const char *pattern)
{
    char line[512];
    int matched = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strstr(line, pattern) != NULL) {
            fputs(line, stdout);
            matched = 1;
        }
    }
    return matched;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: grep <pattern> [file...]\n");
        return 2;
    }

    const char *pattern = argv[1];
    int matched = 0;

    if (argc == 2) {
        matched = grep_stream(stdin, pattern);
    } else {
        for (int i = 2; i < argc; i++) {
            FILE *fp = fopen(argv[i], "r");
            if (!fp) {
                fprintf(stderr, "grep: cannot open '%s'\n", argv[i]);
                return 2;
            }
            if (grep_stream(fp, pattern)) {
                matched = 1;
            }
            fclose(fp);
        }
    }

    return matched ? 0 : 1;
}
