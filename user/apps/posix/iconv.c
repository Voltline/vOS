// FILE: user/apps/posix/iconv.c
// iconv: codeset conversion (POSIX)
//
// usage: iconv [-cs] -f fromcode -t tocode [file...]
//        iconv [-cs] -f fromcode [file...]    (to the codeset of the current locale)
//        iconv -l
// Converts the files ("-" or none for standard input) from one character encoding to another
// with the C library's iconv(). -c leaves out characters that cannot be converted instead of
// stopping, -s keeps quiet about them, and -l lists the encodings that can be named. The exit
// status is 1 when some input could not be converted.

#include <errno.h>
#include <iconv.h>
#include <langinfo.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// the names musl's iconv accepts (src/locale/iconv.c), one encoding per line
static const char *const encodings[] = {
    "UTF-8 UTF8",
    "WCHAR_T",
    "UTF-16BE UTF16BE",
    "UTF-16LE UTF16LE",
    "UTF-32BE UTF32BE",
    "UTF-32LE UTF32LE",
    "UCS-2BE UCS2BE",
    "UCS-2LE UCS2LE",
    "UTF-16 UTF16",
    "UTF-32 UTF32",
    "UCS-2 UCS2",
    "UCS-4 UCS4",
    "ASCII US-ASCII",
    "ISO-8859-1 LATIN1",
    "ISO-8859-2 ISO-8859-3 ISO-8859-4 ISO-8859-5 ISO-8859-6 ISO-8859-7 ISO-8859-8 ISO-8859-9",
    "ISO-8859-10 ISO-8859-11 ISO-8859-13 ISO-8859-14 ISO-8859-15 ISO-8859-16",
    "CP1250 WINDOWS-1250 CP1251 WINDOWS-1251 CP1252 WINDOWS-1252 CP1253 WINDOWS-1253",
    "CP1254 WINDOWS-1254 CP1255 WINDOWS-1255 CP1256 WINDOWS-1256 CP1257 WINDOWS-1257 CP1258 WINDOWS-1258",
    "KOI8-R KOI8-U",
    "CP437 CP850 CP866 CP1047",
    "SHIFT_JIS SJIS CP932",
    "EUC-JP EUCJP ISO-2022-JP",
    "GB18030 GBK GB2312",
    "BIG5 BIG-5 CP950 BIG5-HKSCS",
    "EUC-KR EUCKR KSC5601 KS_C_5601-1987 CP949",
    NULL,
};

static int cflag, sflag, status;
static iconv_t cd;
static const char *from, *to;

static void convert(FILE *f, const char *name) {
    char in[8192], out[32768];
    size_t have = 0;
    int eof = 0;
    unsigned long long offset = 0;
    while (!eof || have) {
        if (!eof) {
            size_t n = fread(in + have, 1, sizeof in - have, f);
            if (n == 0) eof = 1;
            have += n;
        }
        char *ip = in;
        size_t il = have;
        while (il) {
            char *op = out;
            size_t ol = sizeof out;
            size_t r = iconv(cd, &ip, &il, &op, &ol);
            fwrite(out, 1, (size_t)(op - out), stdout);
            if (r != (size_t)-1) break;
            if (errno == E2BIG) continue;
            if (errno == EINVAL && !eof) break; // a character cut by the end of the buffer
            // EILSEQ, or an incomplete character at the end of the input
            if (!sflag)
                fprintf(stderr, "iconv: %s: cannot convert character at byte %llu\n", name,
                        offset + (unsigned long long)(ip - in));
            status = 1;
            if (!cflag) {
                fflush(stdout);
                exit(1);
            }
            ip++;
            il--;
        }
        offset += (unsigned long long)(ip - in);
        memmove(in, ip, il);
        have = il;
        if (eof && il) {
            // what is left cannot be completed
            if (!sflag) fprintf(stderr, "iconv: %s: incomplete character at end of input\n", name);
            status = 1;
            have = 0;
        }
    }
    // the shift sequence that returns a stateful encoding to its initial state
    char *op = out;
    size_t ol = sizeof out;
    iconv(cd, NULL, NULL, &op, &ol);
    fwrite(out, 1, (size_t)(op - out), stdout);
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    int opt, lflag = 0;
    while ((opt = getopt(argc, argv, "csf:t:l")) != -1) {
        switch (opt) {
        case 'c': cflag = 1; break;
        case 's': sflag = 1; break;
        case 'f': from = optarg; break;
        case 't': to = optarg; break;
        case 'l': lflag = 1; break;
        default:
            fprintf(stderr, "usage: iconv [-cs] -f fromcode [-t tocode] [file...]\n       iconv -l\n");
            return 1;
        }
    }
    if (lflag) {
        for (int i = 0; encodings[i]; i++) puts(encodings[i]);
        return fflush(stdout) ? 1 : 0;
    }
    if (!from) from = nl_langinfo(CODESET);
    if (!to) to = nl_langinfo(CODESET);
    // //TRANSLIT and //IGNORE suffixes are left to the library
    cd = iconv_open(to, from);
    if (cd == (iconv_t)-1) {
        fprintf(stderr, "iconv: cannot convert from %s to %s\n", from, to);
        return 1;
    }
    if (optind >= argc) {
        convert(stdin, "-");
    } else {
        for (int i = optind; i < argc; i++) {
            FILE *f = strcmp(argv[i], "-") == 0 ? stdin : fopen(argv[i], "rb");
            if (!f) {
                fprintf(stderr, "iconv: %s: %s\n", argv[i], strerror(errno));
                status = 1;
                continue;
            }
            convert(f, argv[i]);
            if (f != stdin) fclose(f);
        }
    }
    if (fflush(stdout) != 0) return 1;
    return status;
}
