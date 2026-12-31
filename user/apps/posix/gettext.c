// FILE: user/apps/posix/gettext.c
// gettext, ngettext: retrieve text strings from a message catalog (POSIX)
//
// usage: gettext [-e] [-d textdomain] [textdomain] msgid
//        gettext -s [-en] [-d textdomain] msgid...
//        ngettext [-e] [-d textdomain] [textdomain] msgid msgid_plural n
// Prints the translation of msgid from the catalog of the text domain (-d, the textdomain
// operand, or TEXTDOMAIN), found under TEXTDOMAINDIR when it is set, for the locale of
// LC_MESSAGES (the domain "messages" when none is named); msgid itself when there is none. ngettext picks the singular or plural form for
// the count n. -e expands the escapes \a \b \c \f \n \r \t \v \\ and \0nnn in the msgids. -s
// prints each msgid's translation like echo does, with a newline at the end unless -n.

#include <libintl.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int eflag, stop_output;

// expand -e escapes in place; \c ends the output after this string
static char *unescape(char *s) {
    char *o = s, *p = s;
    while (*p) {
        if (*p != '\\' || !p[1]) {
            *o++ = *p++;
            continue;
        }
        p++;
        switch (*p) {
        case 'a': *o++ = '\a'; p++; break;
        case 'b': *o++ = '\b'; p++; break;
        case 'c': stop_output = 1; *o = 0; return s;
        case 'f': *o++ = '\f'; p++; break;
        case 'n': *o++ = '\n'; p++; break;
        case 'r': *o++ = '\r'; p++; break;
        case 't': *o++ = '\t'; p++; break;
        case 'v': *o++ = '\v'; p++; break;
        case '\\': *o++ = '\\'; p++; break;
        case '0': {
            int v = 0, k = 0;
            p++;
            while (k < 3 && *p >= '0' && *p <= '7') {
                v = v * 8 + (*p++ - '0');
                k++;
            }
            *o++ = (char)v;
            break;
        }
        default: *o++ = '\\'; *o++ = *p++; break;
        }
    }
    *o = 0;
    return s;
}

static void usage(int plural) {
    if (plural) fprintf(stderr, "usage: ngettext [-e] [-d textdomain] [textdomain] msgid msgid_plural n\n");
    else
        fprintf(stderr, "usage: gettext [-e] [-d textdomain] [textdomain] msgid\n"
                        "       gettext -s [-en] [-d textdomain] msgid...\n");
    exit(1);
}

int main(int argc, char **argv) {
    const char *prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    int plural = strcmp(prog, "ngettext") == 0;
    int sflag = 0, nflag = 0, opt;
    const char *domain = getenv("TEXTDOMAIN");
    setlocale(LC_ALL, "");
    while ((opt = getopt(argc, argv, plural ? "+ed:" : "+ensd:")) != -1) {
        switch (opt) {
        case 'e': eflag = 1; break;
        case 'n': nflag = 1; break;
        case 's': sflag = 1; break;
        case 'd': domain = optarg; break;
        default: usage(plural);
        }
    }
    int args = argc - optind;
    if (plural) {
        if (args == 4) domain = argv[optind++];
        else if (args != 3) usage(1);
    } else if (!sflag) {
        if (args == 2) domain = argv[optind++];
        else if (args != 1) usage(0);
    }
    const char *dir = getenv("TEXTDOMAINDIR");
    if (domain && *domain && dir && *dir) bindtextdomain(domain, dir);
    if (domain && !*domain) domain = NULL;
    if (plural) {
        char *id = argv[optind], *idp = argv[optind + 1], *end;
        unsigned long n = strtoul(argv[optind + 2], &end, 10);
        if (*end || end == argv[optind + 2]) {
            fprintf(stderr, "ngettext: invalid count: %s\n", argv[optind + 2]);
            return 1;
        }
        if (eflag) {
            unescape(id);
            unescape(idp);
        }
        fputs(domain ? dngettext(domain, id, idp, n) : ngettext(id, idp, n), stdout);
        return fflush(stdout) ? 1 : 0;
    }
    for (int i = optind; i < argc && !stop_output; i++) {
        char *id = argv[i];
        if (eflag) unescape(id);
        if (sflag && i > optind) putchar(' ');
        fputs(domain ? dgettext(domain, id) : gettext(id), stdout);
        if (!sflag) break;
    }
    if (sflag && !nflag && !stop_output) putchar('\n');
    return fflush(stdout) ? 1 : 0;
}
