// FILE: user/apps/posix/pathchk.c
// pathchk: check pathnames (POSIX)
//
// usage: pathchk [-p] [-P] pathname...
// Without -p, each component must fit the NAME_MAX, and the whole the PATH_MAX, of the file
// system it would be on (pathconf of the longest existing prefix), and every existing directory
// on the way must be searchable. -p checks against _POSIX_NAME_MAX and _POSIX_PATH_MAX instead,
// and allows only the portable filename characters. -P rejects an empty pathname and a
// component that starts with '-'. Exits 1 if any pathname fails.

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int pflag, Pflag;

static int portable_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '_' || c == '-';
}

// limit NAME (an _PC_ name) for the directory DIR, or for the nearest existing one above it
static long dir_limit(const char *dir, int name, long fallback) {
    errno = 0;
    long v = pathconf(*dir ? dir : ".", name);
    if (v < 0) return errno == 0 ? -1 : fallback;
    return v;
}

static int check(const char *path) {
    size_t len = strlen(path);
    if (len == 0) {
        if (Pflag) {
            fprintf(stderr, "pathchk: empty pathname\n");
            return 1;
        }
        return 0;
    }
    char *buf = malloc(len + 2);
    if (!buf) {
        perror("pathchk");
        return 1;
    }
    // the existing prefix; limits come from the last directory of it that exists
    char exist_dir[PATH_MAX + 1] = ".";
    int exists = 1;
    long path_max = pflag ? _POSIX_PATH_MAX : dir_limit(path[0] == '/' ? "/" : ".", _PC_PATH_MAX, PATH_MAX);
    if (path[0] == '/') strcpy(exist_dir, "/");
    // POSIX counts PATH_MAX with the terminating NUL; _POSIX_PATH_MAX without it
    if (path_max > 0 && (pflag ? (long)len > path_max : (long)len >= path_max)) {
        fprintf(stderr, "pathchk: %s: pathname longer than %ld bytes\n", path, pflag ? path_max : path_max - 1);
        free(buf);
        return 1;
    }
    size_t i = 0;
    while (i < len) {
        while (i < len && path[i] == '/') i++;
        if (i >= len) break;
        size_t start = i;
        while (i < len && path[i] != '/') i++;
        size_t clen = i - start;
        if (Pflag && path[start] == '-') {
            fprintf(stderr, "pathchk: %s: component starts with '-': %.*s\n", path, (int)clen, path + start);
            free(buf);
            return 1;
        }
        if (pflag) {
            for (size_t k = start; k < i; k++) {
                if (!portable_char(path[k])) {
                    fprintf(stderr, "pathchk: %s: nonportable character '%c' in component %.*s\n", path, path[k],
                            (int)clen, path + start);
                    free(buf);
                    return 1;
                }
            }
        }
        long name_max = pflag ? _POSIX_NAME_MAX : (exists ? dir_limit(exist_dir, _PC_NAME_MAX, NAME_MAX) : NAME_MAX);
        if (name_max > 0 && (long)clen > name_max) {
            fprintf(stderr, "pathchk: %s: component longer than %ld bytes: %.*s\n", path, name_max, (int)clen,
                    path + start);
            free(buf);
            return 1;
        }
        if (!pflag && exists) {
            memcpy(buf, path, i);
            buf[i] = 0;
            struct stat st;
            if (lstat(buf, &st) != 0) {
                if (errno == EACCES) {
                    fprintf(stderr, "pathchk: %s: cannot search directory containing %.*s\n", path, (int)clen,
                            path + start);
                    free(buf);
                    return 1;
                }
                exists = 0;
            } else if (i < len) {
                if (S_ISDIR(st.st_mode) && access(buf, X_OK) != 0) {
                    fprintf(stderr, "pathchk: %s: directory %s is not searchable\n", path, buf);
                    free(buf);
                    return 1;
                }
                if (S_ISDIR(st.st_mode) && strlen(buf) <= PATH_MAX) strcpy(exist_dir, buf);
            }
        }
    }
    free(buf);
    return 0;
}

int main(int argc, char **argv) {
    int opt, status = 0;
    while ((opt = getopt(argc, argv, "pP")) != -1) {
        if (opt == 'p') pflag = 1;
        else if (opt == 'P') Pflag = 1;
        else {
            fprintf(stderr, "usage: pathchk [-p] [-P] pathname...\n");
            return 1;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: pathchk [-p] [-P] pathname...\n");
        return 1;
    }
    for (int i = optind; i < argc; i++) status |= check(argv[i]);
    return status;
}
