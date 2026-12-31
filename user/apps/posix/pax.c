// FILE: user/apps/posix/pax.c
// pax: portable archive interchange (POSIX)
//
// usage: pax [-cdnv] [-H|-L] [-f archive] [-s replstr]... [pattern...]
//        pax -r [-cdiknuv] [-H|-L] [-f archive] [-o options]... [-p string]... [-s replstr]... [pattern...]
//        pax -w [-dituvX] [-H|-L] [-b blocksize] [[-a] -f archive] [-o options]... [-s replstr]...
//               [-x format] [file...]
//        pax -r -w [-diklntuvX] [-H|-L] [-o options]... [-p string]... [-s replstr]... [file...] directory
// Without -r or -w, lists the members of an archive (standard input, or -f's file); -r reads
// them into the file system; -w writes the files named (each directory with what is under it,
// unless -d), or those named one per line on standard input, to an archive; -r -w copies them
// under a directory. Archives may be in the pax format (ustar with extended headers for long
// names, large sizes, and the like; the default for -w), ustar, or cpio (the portable ASCII
// format of POSIX), and newc cpio archives and GNU long names can also be read. Patterns select
// members as the shell matches names; -c selects the rest, and -n only the first member for
// each pattern. -s rewrites names with a basic regular expression as /old/new/[gp], -i asks for
// each new name on the terminal, -k does not overwrite files, -u replaces only older ones, -l
// links instead of copying when it can, -v names each file (lists in the style of ls -l), -t
// keeps the access times of files read, -X stays on each file's own file system, -H and -L
// follow symbolic links (named, or all), -b sets the block size, and -a appends to the archive.
// -p says what to keep of each member: a (not the access time), m (not the modification time),
// o (owner and group), p (mode), e (all of it); the modification time is kept by default. -o
// takes the pax format's options: times (store access and modification times exactly),
// delete=pattern (leave those keywords out), and exthdr.name, globexthdr.name, invalid, and
// linkdata, which are accepted but change nothing here.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <regex.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

enum format { F_NONE, F_PAX, F_USTAR, F_CPIO, F_NEWC };

struct member {
    char *name, *link; // link: symlink target, or the earlier member a hard link names
    mode_t mode;       // with the file type
    uid_t uid;
    gid_t gid;
    char uname[64], gname[64];
    off_t size;
    struct timespec mtime, atime;
    int has_atime;
    dev_t rdev, dev;
    ino_t ino;
    nlink_t nlink;
    int hardlink; // link names a member to link to
};

static int rflag, wflag, aflag, cflag, dflag, iflag, kflag, lflag, nflag, tflag, uflag, vflag, Xflag;
static int Hflag, Lflag;
static int keep_atime, keep_mtime = 1, keep_owner, keep_mode;
static int opt_times;
static char **deleted;
static size_t ndeleted;
static const char *archive;
static size_t blocksize;
static enum format format = F_NONE;
static int status;
static int afd = -1; // the archive
static char **patterns;
static int npatterns;
static int *pattern_used;
static FILE *tty_in, *tty_out;
static const char *dest_dir;

struct subst {
    regex_t re;
    char *repl;
    int global, print;
};
static struct subst *substs;
static size_t nsubsts;

static void warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "pax: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    status = 1;
}

static void fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "pax: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) fatal("out of memory");
    return p;
}

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p) fatal("out of memory");
    return p;
}

// ---- archive input and output ----

static unsigned char *wbuf;
static size_t wlen;
static unsigned long long written;

static void awrite(const void *data, size_t n) {
    const unsigned char *p = data;
    while (n) {
        size_t k = blocksize - wlen;
        if (k > n) k = n;
        memcpy(wbuf + wlen, p, k);
        wlen += k;
        p += k;
        n -= k;
        if (wlen == blocksize) {
            size_t off = 0;
            while (off < blocksize) {
                ssize_t w = write(afd, wbuf + off, blocksize - off);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    fatal("write error on archive: %s", strerror(errno));
                }
                off += (size_t)w;
            }
            wlen = 0;
        }
        written += k;
    }
}

static void apad(size_t to) {
    static const unsigned char zero[512];
    size_t r = (size_t)(written % to);
    if (r) awrite(zero, to - r);
}

static void aflush(void) {
    // the last block is filled with zeros
    if (wlen) {
        memset(wbuf + wlen, 0, blocksize - wlen);
        wlen = blocksize;
        size_t off = 0;
        while (off < blocksize) {
            ssize_t w = write(afd, wbuf + off, blocksize - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                fatal("write error on archive: %s", strerror(errno));
            }
            off += (size_t)w;
        }
        wlen = 0;
    }
}

static unsigned char rbuf[65536];
static size_t rpos, rhave;
static unsigned long long consumed;
static int reof;

static size_t aread(void *data, size_t n) {
    unsigned char *p = data;
    size_t got = 0;
    while (got < n) {
        if (rpos == rhave) {
            if (reof) break;
            ssize_t r = read(afd, rbuf, sizeof rbuf);
            if (r < 0) {
                if (errno == EINTR) continue;
                fatal("read error on archive: %s", strerror(errno));
            }
            if (r == 0) {
                reof = 1;
                break;
            }
            rpos = 0;
            rhave = (size_t)r;
        }
        size_t k = rhave - rpos;
        if (k > n - got) k = n - got;
        memcpy(p + got, rbuf + rpos, k);
        rpos += k;
        got += k;
    }
    consumed += got;
    return got;
}

static void askip(unsigned long long n) {
    unsigned char tmp[8192];
    while (n) {
        size_t k = n > sizeof tmp ? sizeof tmp : (size_t)n;
        size_t got = aread(tmp, k);
        if (got == 0) fatal("unexpected end of archive");
        n -= got;
    }
}

// ---- numbers in headers ----

static unsigned long long octal(const char *s, size_t n) {
    unsigned long long v = 0;
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == 0)) i++;
    // GNU's base-256 for numbers too large for octal
    if (i == 0 && n && (unsigned char)s[0] & 0x80) {
        v = (unsigned char)s[0] & 0x3f;
        for (i = 1; i < n; i++) v = v << 8 | (unsigned char)s[i];
        return v;
    }
    for (; i < n && s[i] >= '0' && s[i] <= '7'; i++) v = v * 8 + (unsigned)(s[i] - '0');
    return v;
}

static int put_octal(char *dst, size_t n, unsigned long long v) {
    // n-1 digits and a NUL
    char tmp[32];
    int len = snprintf(tmp, sizeof tmp, "%0*llo", (int)(n - 1), v);
    if ((size_t)len > n - 1) return 0;
    memcpy(dst, tmp, n - 1);
    dst[n - 1] = 0;
    return 1;
}

// ---- names: patterns and -s ----

static int selected(const char *name) {
    if (npatterns == 0) return 1;
    int match = 0;
    for (int i = 0; i < npatterns; i++) {
        if (nflag && pattern_used[i]) continue;
        size_t pl = strlen(patterns[i]);
        // a pattern for a directory also selects what is under it, unless -d
        if (fnmatch(patterns[i], name, 0) == 0 ||
            (!dflag && strncmp(name, patterns[i], pl) == 0 && name[pl] == '/' && !strpbrk(patterns[i], "*?["))) {
            match = 1;
            if (!cflag) pattern_used[i] = 1;
            break;
        }
    }
    return cflag ? !match : match;
}

static char *apply_substs(const char *name) {
    for (size_t i = 0; i < nsubsts; i++) {
        struct subst *s = &substs[i];
        regmatch_t m[10];
        const char *p = name;
        size_t cap = strlen(name) * 2 + 256, len = 0;
        char *out = xmalloc(cap);
        int any = 0;
        while (regexec(&s->re, p, 10, m, p == name ? 0 : REG_NOTBOL) == 0) {
            any = 1;
            size_t need = len + (size_t)m[0].rm_so + strlen(s->repl) * (strlen(name) + 1) + 2;
            if (need > cap) out = realloc(out, cap = need * 2);
            memcpy(out + len, p, (size_t)m[0].rm_so);
            len += (size_t)m[0].rm_so;
            for (const char *r = s->repl; *r; r++) {
                if (*r == '\\' && r[1] >= '0' && r[1] <= '9') {
                    int k = r[1] - '0';
                    r++;
                    if (m[k].rm_so >= 0) {
                        size_t ml = (size_t)(m[k].rm_eo - m[k].rm_so);
                        memcpy(out + len, p + m[k].rm_so, ml);
                        len += ml;
                    }
                } else if (*r == '&') {
                    size_t ml = (size_t)(m[0].rm_eo - m[0].rm_so);
                    memcpy(out + len, p + m[0].rm_so, ml);
                    len += ml;
                } else {
                    if (*r == '\\' && r[1]) r++;
                    out[len++] = *r;
                }
            }
            if (m[0].rm_eo == m[0].rm_so) {
                if (!p[m[0].rm_eo]) {
                    p += m[0].rm_eo;
                    break;
                }
                out[len++] = p[m[0].rm_eo];
                p += m[0].rm_eo + 1;
            } else {
                p += m[0].rm_eo;
            }
            if (!s->global) break;
        }
        if (!any) {
            free(out);
            continue;
        }
        size_t rest = strlen(p);
        if (len + rest + 1 > cap) out = realloc(out, len + rest + 1);
        memcpy(out + len, p, rest + 1);
        if (s->print) fprintf(stderr, "%s >> %s\n", name, out);
        return out; // the first substitution that applies is the only one
    }
    return xstrdup(name);
}

static void add_subst(const char *arg) {
    char delim = arg[0];
    if (!delim) fatal("invalid -s: %s", arg);
    const char *p = arg + 1;
    char *parts[2];
    for (int k = 0; k < 2; k++) {
        size_t cap = strlen(p) + 1, len = 0;
        char *b = xmalloc(cap);
        while (*p && *p != delim) {
            if (*p == '\\' && p[1] == delim) p++;
            else if (*p == '\\' && p[1]) b[len++] = *p++;
            b[len++] = *p++;
        }
        if (*p != delim) fatal("invalid -s: %s", arg);
        b[len] = 0;
        parts[k] = b;
        p++;
    }
    substs = realloc(substs, (nsubsts + 1) * sizeof *substs);
    struct subst *s = &substs[nsubsts++];
    memset(s, 0, sizeof *s);
    for (; *p; p++) {
        if (*p == 'g') s->global = 1;
        else if (*p == 'p') s->print = 1;
        else fatal("invalid -s flags: %s", arg);
    }
    if (regcomp(&s->re, parts[0], 0) != 0) fatal("invalid regular expression in -s: %s", arg);
    s->repl = parts[1];
    free(parts[0]);
}

// -i: ask for a new name; NULL to skip the file
static char *ask_name(const char *name) {
    if (!tty_in) {
        tty_in = fopen("/dev/tty", "r");
        tty_out = fopen("/dev/tty", "w");
        if (!tty_in || !tty_out) fatal("-i needs a terminal: %s", strerror(errno));
    }
    fprintf(tty_out, "%s: new name ('.' keeps it, empty skips): ", name);
    fflush(tty_out);
    char buf[PATH_MAX];
    if (!fgets(buf, sizeof buf, tty_in)) exit(1);
    buf[strcspn(buf, "\n")] = 0;
    if (!buf[0]) return NULL;
    if (strcmp(buf, ".") == 0) return xstrdup(name);
    return xstrdup(buf);
}

// ---- user and group names ----

static const char *user_name(uid_t uid) {
    static uid_t last = (uid_t)-1;
    static char name[64];
    if (uid != last) {
        struct passwd *pw = getpwuid(uid);
        snprintf(name, sizeof name, "%s", pw ? pw->pw_name : "");
        last = uid;
    }
    return name;
}

static const char *group_name(gid_t gid) {
    static gid_t last = (gid_t)-1;
    static char name[64];
    if (gid != last) {
        struct group *gr = getgrgid(gid);
        snprintf(name, sizeof name, "%s", gr ? gr->gr_name : "");
        last = gid;
    }
    return name;
}

// ---- reading headers ----

static int parse_pax_records(char *data, size_t len, struct member *m, int global) {
    (void)global;
    size_t pos = 0;
    while (pos < len) {
        char *rec = data + pos, *end;
        unsigned long rlen = strtoul(rec, &end, 10);
        if (end == rec || *end != ' ' || rlen == 0 || pos + rlen > len) return 0;
        char *kv = end + 1, *eq = memchr(kv, '=', (size_t)(rec + rlen - kv));
        if (!eq) return 0;
        *eq = 0;
        char *val = eq + 1;
        rec[rlen - 1] = 0; // the newline
        if (strcmp(kv, "path") == 0) {
            free(m->name);
            m->name = xstrdup(val);
        } else if (strcmp(kv, "linkpath") == 0) {
            free(m->link);
            m->link = xstrdup(val);
        } else if (strcmp(kv, "size") == 0) {
            m->size = (off_t)strtoull(val, NULL, 10);
        } else if (strcmp(kv, "uid") == 0) {
            m->uid = (uid_t)strtoul(val, NULL, 10);
        } else if (strcmp(kv, "gid") == 0) {
            m->gid = (gid_t)strtoul(val, NULL, 10);
        } else if (strcmp(kv, "uname") == 0) {
            snprintf(m->uname, sizeof m->uname, "%s", val);
        } else if (strcmp(kv, "gname") == 0) {
            snprintf(m->gname, sizeof m->gname, "%s", val);
        } else if (strcmp(kv, "mtime") == 0 || strcmp(kv, "atime") == 0) {
            struct timespec *ts = kv[0] == 'm' ? &m->mtime : &m->atime;
            char *dot;
            ts->tv_sec = (time_t)strtoll(val, &dot, 10);
            ts->tv_nsec = 0;
            if (*dot == '.') {
                long ns = 0;
                int digits = 0;
                for (char *q = dot + 1; *q >= '0' && *q <= '9' && digits < 9; q++, digits++) ns = ns * 10 + (*q - '0');
                while (digits++ < 9) ns *= 10;
                ts->tv_nsec = ns;
            }
            if (kv[0] == 'a') m->has_atime = 1;
        }
        pos += rlen;
    }
    return 1;
}

// read the next member's header; 0 at the end of the archive
static int read_member(struct member *m) {
    static int detected;
    memset(m, 0, sizeof *m);
    m->nlink = 1;
    char *long_name = NULL, *long_link = NULL;
    struct member ext;
    int have_ext = 0;
    memset(&ext, 0, sizeof ext);
    ext.size = -1;
    for (;;) {
        unsigned char h[512];
        size_t got;
        if (format == F_CPIO || format == F_NEWC || !detected) {
            got = aread(h, 6);
            if (got == 0) return 0;
            if (got < 6) fatal("unexpected end of archive");
            if (!detected) {
                detected = 1;
                if (memcmp(h, "070707", 6) == 0) format = F_CPIO;
                else if (memcmp(h, "070701", 6) == 0 || memcmp(h, "070702", 6) == 0) format = F_NEWC;
                else if (format == F_CPIO || format == F_NEWC) fatal("not a cpio archive");
                else format = format == F_NONE ? F_PAX : format;
            }
            if (format == F_CPIO) {
                char hdr[76];
                memcpy(hdr, h, 6);
                if (aread(hdr + 6, 70) != 70) fatal("unexpected end of archive");
                if (memcmp(hdr, "070707", 6) != 0) fatal("invalid cpio header");
                m->dev = (dev_t)octal(hdr + 6, 6);
                m->ino = (ino_t)octal(hdr + 12, 6);
                m->mode = (mode_t)octal(hdr + 18, 6);
                m->uid = (uid_t)octal(hdr + 24, 6);
                m->gid = (gid_t)octal(hdr + 30, 6);
                m->nlink = (nlink_t)octal(hdr + 36, 6);
                m->rdev = (dev_t)octal(hdr + 42, 6);
                m->mtime.tv_sec = (time_t)octal(hdr + 48, 11);
                size_t namesize = (size_t)octal(hdr + 59, 6);
                m->size = (off_t)octal(hdr + 65, 11);
                m->name = xmalloc(namesize + 1);
                if (aread(m->name, namesize) != namesize) fatal("unexpected end of archive");
                m->name[namesize] = 0;
                if (strcmp(m->name, "TRAILER!!!") == 0) return 0;
                if (S_ISLNK(m->mode)) {
                    m->link = xmalloc((size_t)m->size + 1);
                    if (aread(m->link, (size_t)m->size) != (size_t)m->size) fatal("unexpected end of archive");
                    m->link[m->size] = 0;
                    m->size = 0;
                }
                snprintf(m->uname, sizeof m->uname, "%s", user_name(m->uid));
                snprintf(m->gname, sizeof m->gname, "%s", group_name(m->gid));
                return 1;
            }
            if (format == F_NEWC) {
                char hdr[110];
                memcpy(hdr, h, 6);
                if (aread(hdr + 6, 104) != 104) fatal("unexpected end of archive");
                unsigned long f[13];
                for (int i = 0; i < 13; i++) {
                    char tmp[9];
                    memcpy(tmp, hdr + 6 + i * 8, 8);
                    tmp[8] = 0;
                    f[i] = strtoul(tmp, NULL, 16);
                }
                m->ino = f[0];
                m->mode = (mode_t)f[1];
                m->uid = (uid_t)f[2];
                m->gid = (gid_t)f[3];
                m->nlink = (nlink_t)f[4];
                m->mtime.tv_sec = (time_t)f[5];
                m->size = (off_t)f[6];
                m->dev = makedev(f[7], f[8]);
                m->rdev = makedev(f[9], f[10]);
                size_t namesize = f[11];
                m->name = xmalloc(namesize + 1);
                if (aread(m->name, namesize) != namesize) fatal("unexpected end of archive");
                m->name[namesize] = 0;
                askip((4 - (110 + namesize) % 4) % 4);
                if (strcmp(m->name, "TRAILER!!!") == 0) return 0;
                if (S_ISLNK(m->mode)) {
                    m->link = xmalloc((size_t)m->size + 1);
                    if (aread(m->link, (size_t)m->size) != (size_t)m->size) fatal("unexpected end of archive");
                    m->link[m->size] = 0;
                    askip((4 - (unsigned long long)m->size % 4) % 4);
                    m->size = 0;
                }
                snprintf(m->uname, sizeof m->uname, "%s", user_name(m->uid));
                snprintf(m->gname, sizeof m->gname, "%s", group_name(m->gid));
                return 1;
            }
            if (aread(h + 6, 506) != 506) fatal("unexpected end of archive");
        } else {
            got = aread(h, 512);
            if (got == 0) return 0;
            if (got < 512) fatal("unexpected end of archive");
        }
        // tar: a block of zeros ends the archive
        int zero = 1;
        for (int i = 0; i < 512; i++)
            if (h[i]) zero = 0;
        if (zero) return 0;
        unsigned long sum = 0, want = (unsigned long)octal((char *)h + 148, 8);
        for (int i = 0; i < 512; i++) sum += i >= 148 && i < 156 ? ' ' : h[i];
        if (sum != want) fatal("invalid header (checksum)");
        char type = (char)h[156];
        unsigned long long size = octal((char *)h + 124, 12);
        if (type == 'x' || type == 'g') {
            char *data = xmalloc((size_t)size + 1);
            if (aread(data, (size_t)size) != size) fatal("unexpected end of archive");
            data[size] = 0;
            askip((512 - size % 512) % 512);
            if (type == 'x') {
                have_ext = 1;
                if (!parse_pax_records(data, (size_t)size, &ext, 0)) warn("invalid extended header");
            }
            free(data);
            continue;
        }
        if (type == 'L' || type == 'K') {
            char *data = xmalloc((size_t)size + 1);
            if (aread(data, (size_t)size) != size) fatal("unexpected end of archive");
            data[size] = 0;
            askip((512 - size % 512) % 512);
            if (type == 'L') {
                free(long_name);
                long_name = data;
            } else {
                free(long_link);
                long_link = data;
            }
            continue;
        }
        char name[257], link[101];
        if (memcmp(h + 257, "ustar", 5) == 0 && h[345]) {
            snprintf(name, sizeof name, "%.155s/%.100s", (char *)h + 345, (char *)h);
        } else {
            snprintf(name, sizeof name, "%.100s", (char *)h);
        }
        snprintf(link, sizeof link, "%.100s", (char *)h + 157);
        m->name = xstrdup(long_name ? long_name : name);
        m->link = link[0] || long_link ? xstrdup(long_link ? long_link : link) : NULL;
        free(long_name);
        free(long_link);
        m->mode = (mode_t)(octal((char *)h + 100, 8) & 07777);
        m->uid = (uid_t)octal((char *)h + 108, 8);
        m->gid = (gid_t)octal((char *)h + 116, 8);
        m->size = (off_t)size;
        m->mtime.tv_sec = (time_t)octal((char *)h + 136, 12);
        snprintf(m->uname, sizeof m->uname, "%.32s", (char *)h + 265);
        snprintf(m->gname, sizeof m->gname, "%.32s", (char *)h + 297);
        m->rdev = makedev((unsigned)octal((char *)h + 329, 8), (unsigned)octal((char *)h + 337, 8));
        switch (type) {
        case '1': m->hardlink = 1; m->mode |= S_IFREG; m->size = 0; break;
        case '2': m->mode |= S_IFLNK; m->size = 0; break;
        case '3': m->mode |= S_IFCHR; m->size = 0; break;
        case '4': m->mode |= S_IFBLK; m->size = 0; break;
        case '5': m->mode |= S_IFDIR; m->size = 0; break;
        case '6': m->mode |= S_IFIFO; m->size = 0; break;
        default:
            m->mode |= S_IFREG;
            // old tar marks directories by a trailing slash
            if ((type == 0 || type == '0') && m->name[0] && m->name[strlen(m->name) - 1] == '/') {
                m->mode = (m->mode & 07777) | S_IFDIR;
            }
        }
        if (have_ext) {
            if (ext.name) {
                free(m->name);
                m->name = ext.name;
            }
            if (ext.link) {
                free(m->link);
                m->link = ext.link;
            }
            if (ext.size >= 0 && S_ISREG(m->mode) && !m->hardlink) m->size = ext.size;
            if (ext.uid) m->uid = ext.uid;
            if (ext.gid) m->gid = ext.gid;
            if (ext.uname[0]) memcpy(m->uname, ext.uname, sizeof m->uname);
            if (ext.gname[0]) memcpy(m->gname, ext.gname, sizeof m->gname);
            if (ext.mtime.tv_sec || ext.mtime.tv_nsec) m->mtime = ext.mtime;
            if (ext.has_atime) {
                m->atime = ext.atime;
                m->has_atime = 1;
            }
        }
        // strip the trailing slash of a directory name
        size_t nl = strlen(m->name);
        while (nl > 1 && m->name[nl - 1] == '/') m->name[--nl] = 0;
        return 1;
    }
}

static void skip_data(const struct member *m) {
    askip((unsigned long long)m->size);
    if (format == F_PAX || format == F_USTAR) askip((512 - (unsigned long long)m->size % 512) % 512);
    else if (format == F_NEWC) askip((4 - (unsigned long long)m->size % 4) % 4);
}

// ---- listing ----

static void list_verbose(FILE *f, const struct member *m) {
    char perm[11];
    mode_t md = m->mode;
    perm[0] = S_ISDIR(md) ? 'd' : S_ISLNK(md) ? 'l' : S_ISCHR(md) ? 'c' : S_ISBLK(md) ? 'b' : S_ISFIFO(md) ? 'p' : '-';
    const char *rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) perm[1 + i] = md & (1 << (8 - i)) ? rwx[i] : '-';
    if (md & S_ISUID) perm[3] = perm[3] == 'x' ? 's' : 'S';
    if (md & S_ISGID) perm[6] = perm[6] == 'x' ? 's' : 'S';
    if (md & S_ISVTX) perm[9] = perm[9] == 'x' ? 't' : 'T';
    perm[10] = 0;
    char date[32];
    time_t t = m->mtime.tv_sec;
    struct tm *tm = localtime(&t);
    time_t now = time(NULL);
    if (now - t > 6L * 30 * 24 * 3600 || t > now + 3600) strftime(date, sizeof date, "%b %e  %Y", tm);
    else strftime(date, sizeof date, "%b %e %H:%M", tm);
    char owner[64], group[64];
    if (m->uname[0]) snprintf(owner, sizeof owner, "%s", m->uname);
    else snprintf(owner, sizeof owner, "%u", (unsigned)m->uid);
    if (m->gname[0]) snprintf(group, sizeof group, "%s", m->gname);
    else snprintf(group, sizeof group, "%u", (unsigned)m->gid);
    if (S_ISCHR(md) || S_ISBLK(md))
        fprintf(f, "%s %3lu %-8s %-8s %3u, %3u %s %s", perm, (unsigned long)m->nlink, owner, group, major(m->rdev),
                minor(m->rdev), date, m->name);
    else
        fprintf(f, "%s %3lu %-8s %-8s %8lld %s %s", perm, (unsigned long)m->nlink, owner, group, (long long)m->size,
                date, m->name);
    if (m->hardlink && m->link) fprintf(f, " == %s", m->link);
    else if (S_ISLNK(md) && m->link) fprintf(f, " -> %s", m->link);
    fputc('\n', f);
}

// ---- extracting ----

struct linked {
    dev_t dev;
    ino_t ino;
    char *name;
};
static struct linked *links_seen;
static size_t nlinks_seen;

struct dirfix {
    char *name;
    struct member m;
};
static struct dirfix *dirfixes;
static size_t ndirfixes;

static void make_parents(const char *path) {
    char *p = xstrdup(path);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        struct stat st;
        if (stat(p, &st) != 0) mkdir(p, 0777);
        *s = '/';
    }
    free(p);
}

static void set_attrs(const char *path, const struct member *m, int is_link) {
    if (keep_owner && !is_link) {
        uid_t uid = m->uid;
        gid_t gid = m->gid;
        // the names, when this system knows them, win over the numbers
        if (m->uname[0]) {
            struct passwd *pw = getpwnam(m->uname);
            if (pw) uid = pw->pw_uid;
        }
        if (m->gname[0]) {
            struct group *gr = getgrnam(m->gname);
            if (gr) gid = gr->gr_gid;
        }
        if (lchown(path, uid, gid) != 0 && geteuid() == 0) warn("%s: cannot set owner: %s", path, strerror(errno));
    } else if (keep_owner && is_link) {
        if (lchown(path, m->uid, m->gid) != 0) {}
    }
    if (!is_link) {
        mode_t mode = m->mode & 07777;
        if (!keep_mode) {
            mode_t um = umask(0);
            umask(um);
            mode &= ~um;
        }
        // set-user-ID and set-group-ID stay only with the owner
        if (!keep_owner) mode &= ~(mode_t)(S_ISUID | S_ISGID);
        if (chmod(path, mode) != 0) warn("%s: cannot set mode: %s", path, strerror(errno));
    }
    if (keep_mtime || keep_atime) {
        struct timespec ts[2];
        ts[0].tv_nsec = UTIME_OMIT;
        ts[1].tv_nsec = UTIME_OMIT;
        if (keep_atime) ts[0] = m->has_atime ? m->atime : m->mtime;
        else ts[0].tv_nsec = UTIME_NOW;
        if (keep_mtime) ts[1] = m->mtime;
        if (utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) != 0 && !is_link)
            warn("%s: cannot set times: %s", path, strerror(errno));
    }
}

// remove what is in the way of a new file; 0 when the file must be left alone
static int clear_way(const char *path, const struct member *m) {
    struct stat st;
    if (lstat(path, &st) != 0) return 1;
    if (kflag) return 0;
    if (uflag && st.st_mtime >= m->mtime.tv_sec) return 0;
    if (S_ISDIR(st.st_mode)) {
        if (S_ISDIR(m->mode)) return 1;
        if (rmdir(path) != 0) {
            warn("%s: cannot replace directory: %s", path, strerror(errno));
            return 0;
        }
        return 1;
    }
    if (unlink(path) != 0) {
        warn("%s: %s", path, strerror(errno));
        return 0;
    }
    return 1;
}

// write the member's data (from the archive, or from SRCFD) to a new file
static void extract(struct member *m, int srcfd) {
    char *path = m->name;
    if (vflag) fprintf(stderr, "%s\n", path);
    make_parents(path);
    if (S_ISDIR(m->mode)) {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (kflag) return;
        } else {
            if (!clear_way(path, m)) return;
            if (mkdir(path, 0700) != 0) {
                warn("%s: %s", path, strerror(errno));
                return;
            }
        }
        // its mode and times are set at the end, once nothing more goes into it
        dirfixes = realloc(dirfixes, (ndirfixes + 1) * sizeof *dirfixes);
        dirfixes[ndirfixes].name = xstrdup(path);
        dirfixes[ndirfixes].m = *m;
        ndirfixes++;
        return;
    }
    if (!clear_way(path, m)) {
        if (srcfd < 0) skip_data(m);
        return;
    }
    if (m->hardlink && m->link) {
        if (link(m->link, path) != 0) warn("%s: cannot link to %s: %s", path, m->link, strerror(errno));
        return;
    }
    if (S_ISLNK(m->mode)) {
        if (symlink(m->link ? m->link : "", path) != 0) warn("%s: %s", path, strerror(errno));
        else set_attrs(path, m, 1);
        return;
    }
    if (S_ISCHR(m->mode) || S_ISBLK(m->mode) || S_ISFIFO(m->mode)) {
        if (mknod(path, (m->mode & S_IFMT) | 0600, m->rdev) != 0) warn("%s: %s", path, strerror(errno));
        else set_attrs(path, m, 0);
        return;
    }
    // cpio marks hard links by sharing an inode number: the portable format keeps the data with
    // the first name, newc with the last, so a name without data links to one seen before, and
    // the data relinks the names seen before it
    int relink = 0;
    if ((format == F_CPIO || format == F_NEWC) && m->nlink > 1 && srcfd < 0) {
        for (size_t i = 0; i < nlinks_seen; i++) {
            if (links_seen[i].dev == m->dev && links_seen[i].ino == m->ino) {
                if (m->size == 0) {
                    if (link(links_seen[i].name, path) != 0) warn("%s: %s", path, strerror(errno));
                    return;
                }
                relink = 1;
            }
        }
        links_seen = realloc(links_seen, (nlinks_seen + 1) * sizeof *links_seen);
        links_seen[nlinks_seen].dev = m->dev;
        links_seen[nlinks_seen].ino = m->ino;
        links_seen[nlinks_seen].name = xstrdup(path);
        nlinks_seen++;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        warn("%s: %s", path, strerror(errno));
        if (srcfd < 0) skip_data(m);
        return;
    }
    unsigned char buf[65536];
    unsigned long long left = (unsigned long long)m->size;
    while (left) {
        size_t k = left > sizeof buf ? sizeof buf : (size_t)left;
        ssize_t got;
        if (srcfd >= 0) got = read(srcfd, buf, k);
        else got = (ssize_t)aread(buf, k);
        if (got <= 0) {
            warn("%s: unexpected end of data", path);
            break;
        }
        if (write(fd, buf, (size_t)got) != got) {
            warn("%s: %s", path, strerror(errno));
            if (srcfd >= 0) break;
        }
        left -= (unsigned long long)got;
    }
    close(fd);
    if (srcfd < 0) {
        if (format == F_PAX || format == F_USTAR) askip((512 - (unsigned long long)m->size % 512) % 512);
        else if (format == F_NEWC) askip((4 - (unsigned long long)m->size % 4) % 4);
    }
    set_attrs(path, m, 0);
    for (size_t i = 0; relink && i + 1 < nlinks_seen; i++) {
        if (links_seen[i].dev != m->dev || links_seen[i].ino != m->ino) continue;
        unlink(links_seen[i].name);
        if (link(path, links_seen[i].name) != 0) warn("%s: %s", links_seen[i].name, strerror(errno));
    }
}

static int cmp_dirfix(const void *a, const void *b) {
    // the deepest first, so that a parent's times are set after its children's
    return strcmp(((const struct dirfix *)b)->name, ((const struct dirfix *)a)->name);
}

static void fix_dirs(void) {
    qsort(dirfixes, ndirfixes, sizeof *dirfixes, cmp_dirfix);
    for (size_t i = 0; i < ndirfixes; i++) set_attrs(dirfixes[i].name, &dirfixes[i].m, 0);
}

// the name a member gets after -s and -i, or NULL to leave it out
static char *rename_member(const char *name) {
    char *n = apply_substs(name);
    if (!*n) {
        free(n);
        return NULL;
    }
    if (iflag) {
        char *asked = ask_name(n);
        free(n);
        n = asked;
    }
    return n;
}

static void list_or_read(void) {
    struct member m;
    while (read_member(&m)) {
        if (!selected(m.name)) {
            skip_data(&m);
            continue;
        }
        char *n = rename_member(m.name);
        if (!n) {
            skip_data(&m);
            continue;
        }
        free(m.name);
        m.name = n;
        if (m.hardlink && m.link && nsubsts) {
            char *l = apply_substs(m.link);
            free(m.link);
            m.link = l;
        }
        if (!rflag) {
            if (vflag) list_verbose(stdout, &m);
            else printf("%s\n", m.name);
            skip_data(&m);
        } else {
            extract(&m, -1);
        }
        free(m.name);
        free(m.link);
    }
    if (rflag) fix_dirs();
}

// ---- writing ----

static void ext_record(char **buf, size_t *len, const char *key, const char *val) {
    // "len key=value\n", where len counts itself
    size_t base = strlen(key) + strlen(val) + 3;
    size_t digits = 1, total;
    for (;;) {
        total = base + digits;
        char tmp[32];
        size_t d = (size_t)snprintf(tmp, sizeof tmp, "%zu", total);
        if (d == digits) break;
        digits = d;
    }
    for (size_t i = 0; i < ndeleted; i++)
        if (fnmatch(deleted[i], key, 0) == 0) return;
    *buf = realloc(*buf, *len + total + 1);
    snprintf(*buf + *len, total + 1, "%zu %s=%s\n", total, key, val);
    *len += total;
}

static void ustar_header(unsigned char *h, const char *name, const struct member *m, char type, unsigned long long size) {
    memset(h, 0, 512);
    size_t nl = strlen(name);
    if (nl <= 100) {
        memcpy(h, name, nl);
    } else {
        // split at a slash: up to 155 bytes of prefix and 100 of name
        const char *split = NULL;
        for (const char *s = name + nl - 1; s > name; s--) {
            if (*s == '/' && (size_t)(s - name) <= 155 && nl - (size_t)(s - name) - 1 <= 100 && s[1]) {
                split = s;
                break;
            }
        }
        if (split) {
            memcpy(h + 345, name, (size_t)(split - name));
            memcpy(h, split + 1, nl - (size_t)(split - name) - 1);
        } else {
            memcpy(h, name, 100);
        }
    }
    put_octal((char *)h + 100, 8, m->mode & 07777);
    if (!put_octal((char *)h + 108, 8, m->uid)) put_octal((char *)h + 108, 8, 0);
    if (!put_octal((char *)h + 116, 8, m->gid)) put_octal((char *)h + 116, 8, 0);
    if (!put_octal((char *)h + 124, 12, size)) put_octal((char *)h + 124, 12, 0);
    unsigned long long mt = m->mtime.tv_sec < 0 ? 0 : (unsigned long long)m->mtime.tv_sec;
    if (!put_octal((char *)h + 136, 12, mt)) put_octal((char *)h + 136, 12, 077777777777ULL);
    h[156] = (unsigned char)type;
    if (m->link && (type == '1' || type == '2')) memcpy(h + 157, m->link, strlen(m->link) > 100 ? 100 : strlen(m->link));
    memcpy(h + 257, "ustar", 6);
    memcpy(h + 263, "00", 2);
    memcpy(h + 265, m->uname, strlen(m->uname) > 31 ? 31 : strlen(m->uname));
    memcpy(h + 297, m->gname, strlen(m->gname) > 31 ? 31 : strlen(m->gname));
    if (type == '3' || type == '4') {
        put_octal((char *)h + 329, 8, major(m->rdev));
        put_octal((char *)h + 337, 8, minor(m->rdev));
    } else {
        put_octal((char *)h + 329, 8, 0);
        put_octal((char *)h + 337, 8, 0);
    }
    memset(h + 148, ' ', 8);
    unsigned long sum = 0;
    for (int i = 0; i < 512; i++) sum += h[i];
    snprintf((char *)h + 148, 8, "%06lo", sum);
    h[155] = ' ';
}

static int fits_ustar_name(const char *name) {
    size_t nl = strlen(name);
    if (nl <= 100) return 1;
    for (const char *s = name + nl - 1; s > name; s--)
        if (*s == '/' && (size_t)(s - name) <= 155 && nl - (size_t)(s - name) - 1 <= 100 && s[1]) return 1;
    return 0;
}

static int ascii(const char *s) {
    for (; *s; s++)
        if ((unsigned char)*s >= 0x80) return 0;
    return 1;
}

static void write_header(struct member *m, const char *name) {
    char type = 0;
    if (format == F_CPIO) goto cpio;
    if (m->hardlink) type = '1';
    else if (S_ISREG(m->mode)) type = '0';
    else if (S_ISDIR(m->mode)) type = '5';
    else if (S_ISLNK(m->mode)) type = '2';
    else if (S_ISCHR(m->mode)) type = '3';
    else if (S_ISBLK(m->mode)) type = '4';
    else if (S_ISFIFO(m->mode)) type = '6';
    else {
        warn("%s: cannot archive this type of file", name);
        return;
    }
cpio:
    if (format == F_CPIO) {
        if (m->mode && !S_ISREG(m->mode) && !S_ISDIR(m->mode) && !S_ISLNK(m->mode) && !S_ISCHR(m->mode) &&
            !S_ISBLK(m->mode) && !S_ISFIFO(m->mode)) {
            warn("%s: cannot archive this type of file", name);
            return;
        }
        char hdr[77];
        const char *data_link = S_ISLNK(m->mode) ? m->link : NULL;
        unsigned long long size = data_link ? strlen(data_link) : (unsigned long long)m->size;
        if (size > 077777777777ULL) {
            warn("%s: too large for cpio", name);
            return;
        }
        snprintf(hdr, sizeof hdr, "070707%06lo%06lo%06lo%06lo%06lo%06lo%06lo%011llo%06lo%011llo",
                 (unsigned long)(m->dev & 0777777), (unsigned long)(m->ino & 0777777), (unsigned long)(m->mode & 0777777),
                 (unsigned long)(m->uid & 0777777), (unsigned long)(m->gid & 0777777),
                 (unsigned long)(m->nlink & 0777777), (unsigned long)(m->rdev & 0777777),
                 (unsigned long long)(m->mtime.tv_sec < 0 ? 0 : m->mtime.tv_sec) & 077777777777ULL,
                 (unsigned long)(strlen(name) + 1), size & 077777777777ULL);
        awrite(hdr, 76);
        awrite(name, strlen(name) + 1);
        if (data_link) awrite(data_link, strlen(data_link));
        return;
    }
    unsigned long long size = type == '0' ? (unsigned long long)m->size : 0;
    int need_ext = 0;
    char *ext = NULL;
    size_t extlen = 0;
    char num[64];
    if (!fits_ustar_name(name) || (format == F_PAX && !ascii(name))) {
        if (format == F_USTAR) {
            warn("%s: name too long for ustar", name);
            return;
        }
        ext_record(&ext, &extlen, "path", name);
        need_ext = 1;
    }
    if (m->link && (type == '1' || type == '2') && (strlen(m->link) > 100 || (format == F_PAX && !ascii(m->link)))) {
        if (format == F_USTAR) {
            warn("%s: link name too long for ustar", name);
            return;
        }
        ext_record(&ext, &extlen, "linkpath", m->link);
        need_ext = 1;
    }
    if (size > 077777777777ULL) {
        if (format == F_USTAR) {
            warn("%s: too large for ustar", name);
            return;
        }
        snprintf(num, sizeof num, "%llu", size);
        ext_record(&ext, &extlen, "size", num);
        need_ext = 1;
    }
    if (m->uid > 07777777 && format == F_PAX) {
        snprintf(num, sizeof num, "%u", (unsigned)m->uid);
        ext_record(&ext, &extlen, "uid", num);
        need_ext = 1;
    }
    if (m->gid > 07777777 && format == F_PAX) {
        snprintf(num, sizeof num, "%u", (unsigned)m->gid);
        ext_record(&ext, &extlen, "gid", num);
        need_ext = 1;
    }
    if (format == F_PAX && (strlen(m->uname) > 31 || !ascii(m->uname))) {
        ext_record(&ext, &extlen, "uname", m->uname);
        need_ext = 1;
    }
    if (format == F_PAX && (strlen(m->gname) > 31 || !ascii(m->gname))) {
        ext_record(&ext, &extlen, "gname", m->gname);
        need_ext = 1;
    }
    if (format == F_PAX && (opt_times || m->mtime.tv_sec < 0 || (unsigned long long)m->mtime.tv_sec > 077777777777ULL)) {
        snprintf(num, sizeof num, "%lld.%09ld", (long long)m->mtime.tv_sec, (long)m->mtime.tv_nsec);
        ext_record(&ext, &extlen, "mtime", num);
        if (opt_times && m->has_atime) {
            snprintf(num, sizeof num, "%lld.%09ld", (long long)m->atime.tv_sec, (long)m->atime.tv_nsec);
            ext_record(&ext, &extlen, "atime", num);
        }
        need_ext = 1;
    }
    unsigned char h[512];
    if (need_ext && extlen) {
        // the extended header's own name: the directory of the file, PaxHeaders, its last component
        const char *base = strrchr(name, '/');
        char xname[PATH_MAX];
        if (base && base != name) snprintf(xname, sizeof xname, "%.*s/PaxHeaders/%s", (int)(base - name), name, base + 1);
        else snprintf(xname, sizeof xname, "PaxHeaders/%s", base ? base + 1 : name);
        if (strlen(xname) > 100) xname[100] = 0;
        struct member xm = *m;
        xm.mode = 0644 | S_IFREG;
        xm.link = NULL;
        ustar_header(h, xname, &xm, 'x', extlen);
        awrite(h, 512);
        awrite(ext, extlen);
        apad(512);
    }
    free(ext);
    ustar_header(h, name, m, type, size);
    awrite(h, 512);
}

struct seen {
    dev_t dev;
    ino_t ino;
    char *name;
};
static struct seen *seen;
static size_t nseen;

static void copy_file_into(struct member *m, const char *src);

// archive or copy one file; DEPTH is 0 for an operand
static void do_path(const char *path, int depth, dev_t root_dev) {
    struct stat st;
    int follow = Lflag || (Hflag && depth == 0);
    if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) {
        warn("%s: %s", path, strerror(errno));
        return;
    }
    if (Xflag && depth > 0 && st.st_dev != root_dev) return;
    struct member m;
    memset(&m, 0, sizeof m);
    m.mode = st.st_mode;
    m.uid = st.st_uid;
    m.gid = st.st_gid;
    snprintf(m.uname, sizeof m.uname, "%s", user_name(st.st_uid));
    snprintf(m.gname, sizeof m.gname, "%s", group_name(st.st_gid));
    m.size = S_ISREG(st.st_mode) ? st.st_size : 0;
    m.mtime = st.st_mtim;
    m.atime = st.st_atim;
    m.has_atime = 1;
    m.rdev = st.st_rdev;
    m.dev = st.st_dev;
    m.ino = st.st_ino;
    m.nlink = st.st_nlink;
    char linkbuf[PATH_MAX];
    if (S_ISLNK(st.st_mode)) {
        ssize_t n = readlink(path, linkbuf, sizeof linkbuf - 1);
        if (n < 0) {
            warn("%s: %s", path, strerror(errno));
            return;
        }
        linkbuf[n] = 0;
        m.link = linkbuf;
    }
    char *name = rename_member(path);
    if (name && (npatterns == 0 || selected(path))) {
        // hard links: the second and later names point at the first
        if (S_ISREG(st.st_mode) && st.st_nlink > 1) {
            for (size_t i = 0; i < nseen; i++) {
                if (seen[i].dev == st.st_dev && seen[i].ino == st.st_ino) {
                    m.hardlink = 1;
                    m.link = seen[i].name;
                    if (format != F_CPIO) m.size = 0;
                    break;
                }
            }
            if (!m.hardlink) {
                seen = realloc(seen, (nseen + 1) * sizeof *seen);
                seen[nseen].dev = st.st_dev;
                seen[nseen].ino = st.st_ino;
                seen[nseen].name = xstrdup(name);
                nseen++;
            }
        }
        if (uflag && wflag && !rflag) {
            // -u with -w: nothing to compare against in a new archive
        }
        if (rflag && wflag) {
            copy_file_into(&m, path);
        } else {
            if (vflag) fprintf(stderr, "%s\n", name);
            if (format == F_CPIO && m.hardlink) {
                // cpio links share the inode number; the data goes with the first name only
                m.hardlink = 0;
                m.size = 0;
            }
            write_header(&m, name);
            if (S_ISREG(st.st_mode) && !m.hardlink && m.size > 0) {
                int fd = open(path, O_RDONLY);
                unsigned long long left = (unsigned long long)m.size;
                unsigned char buf[65536];
                if (fd < 0) warn("%s: %s", path, strerror(errno));
                while (left) {
                    size_t k = left > sizeof buf ? sizeof buf : (size_t)left;
                    ssize_t got = fd >= 0 ? read(fd, buf, k) : -1;
                    if (got <= 0) {
                        // the file shrank: the archive still needs the size it promised
                        if (fd >= 0) warn("%s: file changed size", path);
                        memset(buf, 0, k);
                        got = (ssize_t)k;
                    }
                    awrite(buf, (size_t)got);
                    left -= (unsigned long long)got;
                }
                if (fd >= 0) close(fd);
                if (tflag) {
                    struct timespec ts[2] = {st.st_atim, {0, UTIME_OMIT}};
                    utimensat(AT_FDCWD, path, ts, 0);
                }
                if (format != F_CPIO) apad(512);
            }
        }
    }
    free(name);
    if (S_ISDIR(st.st_mode) && !dflag) {
        DIR *d = opendir(path);
        if (!d) {
            warn("%s: %s", path, strerror(errno));
            return;
        }
        char **names = NULL;
        size_t n = 0;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            names = realloc(names, (n + 1) * sizeof *names);
            names[n++] = xstrdup(e->d_name);
        }
        closedir(d);
        for (size_t i = 1; i < n; i++)
            for (size_t k = i; k > 0 && strcmp(names[k - 1], names[k]) > 0; k--) {
                char *t = names[k];
                names[k] = names[k - 1];
                names[k - 1] = t;
            }
        for (size_t i = 0; i < n; i++) {
            size_t pl = strlen(path);
            char *child = xmalloc(pl + strlen(names[i]) + 2);
            sprintf(child, "%s%s%s", path, pl && path[pl - 1] == '/' ? "" : "/", names[i]);
            do_path(child, depth + 1, depth == 0 ? st.st_dev : root_dev);
            free(child);
            free(names[i]);
        }
        free(names);
    }
}

// -rw: the member becomes DEST_DIR/name
static void copy_file_into(struct member *m, const char *src) {
    char *rel = apply_substs(src);
    const char *r = rel;
    while (*r == '/') r++;
    char *dst = xmalloc(strlen(dest_dir) + strlen(r) + 2);
    sprintf(dst, "%s/%s", dest_dir, *r ? r : ".");
    free(rel);
    struct member c = *m;
    c.name = dst;
    struct stat ds, ss;
    if (stat(dst, &ds) == 0 && stat(src, &ss) == 0 && ds.st_dev == ss.st_dev && ds.st_ino == ss.st_ino &&
        !S_ISDIR(ss.st_mode)) {
        warn("%s: is the same file as %s", dst, src);
        free(dst);
        return;
    }
    if (m->hardlink && m->link) {
        char *ld = xmalloc(strlen(dest_dir) + strlen(m->link) + 2);
        const char *l = m->link;
        while (*l == '/') l++;
        sprintf(ld, "%s/%s", dest_dir, l);
        c.link = ld;
        extract(&c, -1);
        free(ld);
        free(dst);
        return;
    }
    if (lflag && S_ISREG(m->mode)) {
        make_parents(dst);
        if (clear_way(dst, m) && link(src, dst) == 0) {
            if (vflag) fprintf(stderr, "%s\n", dst);
            free(dst);
            return;
        }
    }
    if (S_ISREG(m->mode)) {
        int fd = open(src, O_RDONLY);
        if (fd < 0) {
            warn("%s: %s", src, strerror(errno));
            free(dst);
            return;
        }
        c.hardlink = 0;
        extract(&c, fd);
        close(fd);
    } else {
        extract(&c, -1);
    }
    free(dst);
}

static void write_mode(char **files, int nfiles) {
    if (nfiles) {
        for (int i = 0; i < nfiles; i++) do_path(files[i], 0, 0);
    } else {
        char *line = NULL;
        size_t cap = 0;
        ssize_t n;
        while ((n = getline(&line, &cap, stdin)) > 0) {
            if (line[n - 1] == '\n') line[--n] = 0;
            if (!*line) continue;
            do_path(line, 0, 0);
        }
        free(line);
    }
    if (rflag) {
        fix_dirs();
        return;
    }
    if (format == F_CPIO) {
        struct member t;
        memset(&t, 0, sizeof t);
        t.nlink = 1;
        write_header(&t, "TRAILER!!!");
        aflush();
    } else {
        static const unsigned char zero[1024];
        awrite(zero, 1024);
        aflush();
    }
}

// -a: position the archive at its end
static void seek_end(void) {
    struct member m;
    off_t last_end = 0;
    while (read_member(&m)) {
        skip_data(&m);
        last_end = (off_t)consumed;
        free(m.name);
        free(m.link);
    }
    if (format == F_CPIO) {
        // the trailer is overwritten
        last_end = (off_t)consumed - 76 - 11;
        if (last_end < 0) last_end = 0;
    }
    if (lseek(afd, last_end, SEEK_SET) < 0) fatal("cannot append to %s: %s", archive, strerror(errno));
    written = (unsigned long long)last_end;
    // the block holding the end is rewritten from the start of that block
    size_t partial = (size_t)(last_end % (off_t)blocksize);
    if (partial) {
        if (lseek(afd, last_end - (off_t)partial, SEEK_SET) < 0 || read(afd, wbuf, partial) != (ssize_t)partial)
            fatal("cannot append to %s", archive);
        lseek(afd, last_end - (off_t)partial, SEEK_SET);
        wlen = partial;
    }
    if (format == F_NONE) format = F_PAX;
}

static void parse_p(const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case 'a': keep_atime = 0; break;
        case 'e': keep_atime = keep_mtime = keep_owner = keep_mode = 1; break;
        case 'm': keep_mtime = 0; break;
        case 'o': keep_owner = 1; break;
        case 'p': keep_mode = 1; break;
        default: fatal("invalid -p string: %c", *s);
        }
    }
}

static void parse_o(char *s) {
    for (char *kv = strtok(s, ","); kv; kv = strtok(NULL, ",")) {
        char *eq = strchr(kv, '=');
        size_t kl = eq ? (size_t)(eq - kv) : strlen(kv);
        if (eq && kl > 0 && eq[-1] == ':') kl--;
        if (strncmp(kv, "times", kl) == 0 && kl == 5) opt_times = 1;
        else if (strncmp(kv, "delete", kl) == 0 && kl == 6 && eq) {
            deleted = realloc(deleted, (ndeleted + 1) * sizeof *deleted);
            deleted[ndeleted++] = xstrdup(eq + 1);
        } else if ((kl == 11 && strncmp(kv, "exthdr.name", kl) == 0) || (kl == 15 && strncmp(kv, "globexthdr.name", kl) == 0) ||
                   (kl == 7 && strncmp(kv, "invalid", kl) == 0) || (kl == 8 && strncmp(kv, "linkdata", kl) == 0)) {
            // accepted, with no effect here
        } else {
            fatal("unsupported -o option: %s", kv);
        }
    }
}

static void usage(void) {
    fprintf(stderr, "usage: pax [-cdnv] [-H|-L] [-f archive] [-s replstr]... [pattern...]\n"
                    "       pax -r [-cdiknuv] [-H|-L] [-f archive] [-o options]... [-p string]... [-s replstr]...\n"
                    "              [pattern...]\n"
                    "       pax -w [-dituvX] [-H|-L] [-b blocksize] [[-a] -f archive] [-o options]... [-s replstr]...\n"
                    "              [-x format] [file...]\n"
                    "       pax -r -w [-diklntuvX] [-H|-L] [-o options]... [-p string]... [-s replstr]... [file...]\n"
                    "              directory\n");
    exit(1);
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "ab:cdf:HiklLno:p:rs:tuvwx:X")) != -1) {
        switch (opt) {
        case 'a': aflag = 1; break;
        case 'b': {
            char *end;
            unsigned long v = strtoul(optarg, &end, 10);
            if (*end == 'b') v *= 512, end++;
            else if (*end == 'k') v *= 1024, end++;
            if (*end || v == 0 || v % 512 || v > 32256) fatal("invalid block size: %s", optarg);
            blocksize = v;
            break;
        }
        case 'c': cflag = 1; break;
        case 'd': dflag = 1; break;
        case 'f': archive = optarg; break;
        case 'H': Hflag = 1; Lflag = 0; break;
        case 'i': iflag = 1; break;
        case 'k': kflag = 1; break;
        case 'l': lflag = 1; break;
        case 'L': Lflag = 1; Hflag = 0; break;
        case 'n': nflag = 1; break;
        case 'o': parse_o(optarg); break;
        case 'p': parse_p(optarg); break;
        case 'r': rflag = 1; break;
        case 's': add_subst(optarg); break;
        case 't': tflag = 1; break;
        case 'u': uflag = 1; break;
        case 'v': vflag = 1; break;
        case 'w': wflag = 1; break;
        case 'x':
            if (strcmp(optarg, "pax") == 0) format = F_PAX;
            else if (strcmp(optarg, "ustar") == 0) format = F_USTAR;
            else if (strcmp(optarg, "cpio") == 0) format = F_CPIO;
            else fatal("unsupported format: %s (pax, ustar, and cpio are)", optarg);
            break;
        case 'X': Xflag = 1; break;
        default: usage();
        }
    }
    if (geteuid() == 0 && !wflag) keep_owner = keep_owner || 0;
    char **ops = argv + optind;
    int nops = argc - optind;
    if (rflag && wflag) {
        if (nops < 1) usage();
        dest_dir = ops[nops - 1];
        struct stat st;
        if (stat(dest_dir, &st) != 0 || !S_ISDIR(st.st_mode)) fatal("%s: not a directory", dest_dir);
        write_mode(ops, nops - 1);
        return status;
    }
    if (wflag) {
        if (format == F_NONE && !aflag) format = F_PAX;
        if (!blocksize) blocksize = format == F_CPIO ? 5120 : 10240;
        wbuf = xmalloc(blocksize);
        if (archive && strcmp(archive, "-") != 0) {
            afd = open(archive, aflag ? O_RDWR : O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (afd < 0) fatal("%s: %s", archive, strerror(errno));
        } else {
            if (aflag) fatal("-a needs -f");
            afd = 1;
        }
        if (aflag) seek_end();
        write_mode(ops, nops);
        if (archive && close(afd) != 0) fatal("%s: %s", archive, strerror(errno));
        return status;
    }
    // list or read
    if (aflag || tflag || Xflag || lflag) usage();
    patterns = ops;
    npatterns = nops;
    pattern_used = calloc((size_t)(nops ? nops : 1), sizeof *pattern_used);
    if (archive && strcmp(archive, "-") != 0) {
        afd = open(archive, O_RDONLY);
        if (afd < 0) fatal("%s: %s", archive, strerror(errno));
    } else {
        afd = 0;
    }
    list_or_read();
    for (int i = 0; i < npatterns; i++)
        if (!pattern_used[i] && !cflag) warn("%s: not found in archive", patterns[i]);
    if (fflush(stdout) != 0) return 1;
    return status;
}
