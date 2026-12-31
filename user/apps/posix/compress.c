// FILE: user/apps/posix/compress.c
// compress, uncompress: compress and expand data with adaptive Lempel-Ziv coding (POSIX)
//
// usage: compress [-fv] [-b bits] [file...]
//        compress [-cfv] [-b bits] [file]
//        uncompress [-cfv] [file...]
// compress replaces each file with file.Z, in the format of compress(1): the bytes 0x1f 0x9d,
// a byte with the largest code size (9 to 16 bits, -b, 16 by default) and 0x80 for block mode,
// then LZW codes packed from the low bit up, in groups of eight codes that are padded out when
// the code size grows or the table is cleared. The new file keeps the old one's mode, owner,
// and times. A file that would not get smaller is left alone unless -f, which also overwrites
// an existing file.Z. -c writes to standard output and keeps the file; without files,
// standard input goes to standard output. -v reports the reduction. uncompress (also run as
// compress -d) restores file from file.Z.
//
// Exit status: 0, 1 on an error, 2 when some file was left uncompressed because it would have
// grown.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAGIC1 0x1f
#define MAGIC2 0x9d
#define BLOCK_MODE 0x80
#define CLEAR 256
#define FIRST 257
#define CHECK_GAP 10000
#define HSIZE 69001 // a prime, about 95% occupancy for 16 bits

static int cflag, fflag, vflag, maxbits = 16, status;

// ---- output of codes ----

struct coder {
    FILE *out;
    unsigned char buf[16];
    int offset, n_bits;
    int32_t maxcode, maxmaxcode, free_ent;
    int clear_flg;
    long long bytes_out;
};

static void output(struct coder *c, int32_t code) {
    if (code >= 0) {
        int r_off = c->offset, bits = c->n_bits;
        unsigned char *bp = c->buf + (r_off >> 3);
        r_off &= 7;
        // the low bits of the code go into the high bits of the current byte
        *bp = (unsigned char)((*bp & ((1 << r_off) - 1)) | (code << r_off));
        bp++;
        bits -= 8 - r_off;
        code >>= 8 - r_off;
        if (bits >= 8) {
            *bp++ = (unsigned char)code;
            code >>= 8;
            bits -= 8;
        }
        if (bits) *bp = (unsigned char)code;
        c->offset += c->n_bits;
        if (c->offset == c->n_bits * 8) {
            fwrite(c->buf, 1, (size_t)c->n_bits, c->out);
            c->bytes_out += c->n_bits;
            c->offset = 0;
            memset(c->buf, 0, sizeof c->buf);
        }
        // a new code size, or a clear, starts a new group
        if (c->free_ent > c->maxcode || c->clear_flg) {
            if (c->offset > 0) {
                fwrite(c->buf, 1, (size_t)c->n_bits, c->out);
                c->bytes_out += c->n_bits;
            }
            c->offset = 0;
            memset(c->buf, 0, sizeof c->buf);
            if (c->clear_flg) {
                c->n_bits = 9;
                c->maxcode = 511;
                c->clear_flg = 0;
            } else {
                c->n_bits++;
                c->maxcode = c->n_bits == maxbits ? c->maxmaxcode : (1 << c->n_bits) - 1;
            }
        }
    } else {
        if (c->offset > 0) {
            int n = (c->offset + 7) / 8;
            fwrite(c->buf, 1, (size_t)n, c->out);
            c->bytes_out += n;
        }
        c->offset = 0;
    }
}

static int32_t htab[HSIZE];
static uint16_t codetab[HSIZE];

// compress IN to OUT; returns the number of bytes written, or -1 on a read error
static long long do_compress(FILE *in, FILE *out, long long *bytes_in) {
    struct coder c = {.out = out, .n_bits = 9, .maxcode = 511, .free_ent = FIRST};
    c.maxmaxcode = 1 << maxbits;
    long long in_count = 0, checkpoint = CHECK_GAP, ratio = 0;
    putc(MAGIC1, out);
    putc(MAGIC2, out);
    putc(maxbits | BLOCK_MODE, out);
    c.bytes_out = 3;
    memset(htab, 0xff, sizeof htab);
    int hshift = 0;
    for (long fcode = HSIZE; fcode < 65536L; fcode *= 2) hshift++;
    hshift = 8 - hshift;
    int ch = getc(in);
    if (ch == EOF) {
        *bytes_in = 0;
        return ferror(in) ? -1 : c.bytes_out;
    }
    int32_t ent = ch;
    in_count = 1;
    while ((ch = getc(in)) != EOF) {
        in_count++;
        int32_t fcode = (int32_t)(((long)ch << maxbits) + ent);
        long i = ((long)ch << hshift) ^ ent;
        if (htab[i] == fcode) {
            ent = codetab[i];
            continue;
        }
        if (htab[i] >= 0) {
            long disp = HSIZE - i;
            if (i == 0) disp = 1;
            for (;;) {
                if ((i -= disp) < 0) i += HSIZE;
                if (htab[i] == fcode) break;
                if (htab[i] < 0) break;
            }
            if (htab[i] == fcode) {
                ent = codetab[i];
                continue;
            }
        }
        output(&c, ent);
        ent = ch;
        if (c.free_ent < c.maxmaxcode) {
            codetab[i] = (uint16_t)c.free_ent++;
            htab[i] = fcode;
        } else if (in_count >= checkpoint) {
            // the table is full: start over when the ratio stops improving
            checkpoint = in_count + CHECK_GAP;
            long long rat;
            if (in_count > 0x007fffff) {
                rat = c.bytes_out >> 8;
                rat = rat == 0 ? 0x7fffffff : in_count / rat;
            } else {
                rat = (in_count << 8) / c.bytes_out;
            }
            if (rat > ratio) {
                ratio = rat;
            } else {
                ratio = 0;
                memset(htab, 0xff, sizeof htab);
                c.free_ent = FIRST;
                c.clear_flg = 1;
                output(&c, CLEAR);
            }
        }
    }
    output(&c, ent);
    output(&c, -1);
    *bytes_in = in_count;
    if (ferror(in)) return -1;
    return c.bytes_out;
}

static uint16_t prefix[1 << 16];
static unsigned char suffix[1 << 16], stack[1 << 16];

struct decoder {
    FILE *in;
    unsigned char buf[16];
    int offset, size, n_bits, maxbits, clear_flg;
    int32_t maxcode, maxmaxcode, free_ent;
};

static int32_t getcode(struct decoder *d) {
    if (d->clear_flg > 0 || d->offset >= d->size || d->free_ent > d->maxcode) {
        if (d->free_ent > d->maxcode) {
            d->n_bits++;
            d->maxcode = d->n_bits == d->maxbits ? d->maxmaxcode : (1 << d->n_bits) - 1;
        }
        if (d->clear_flg > 0) {
            d->maxcode = 511;
            d->n_bits = 9;
            d->clear_flg = 0;
        }
        d->size = (int)fread(d->buf, 1, (size_t)d->n_bits, d->in);
        if (d->size <= 0) return -1;
        d->offset = 0;
        d->size = (d->size << 3) - (d->n_bits - 1);
    }
    int r_off = d->offset, bits = d->n_bits;
    unsigned char *bp = d->buf + (r_off >> 3);
    r_off &= 7;
    int32_t code = *bp++ >> r_off;
    bits -= 8 - r_off;
    r_off = 8 - r_off;
    if (bits >= 8) {
        code |= *bp++ << r_off;
        r_off += 8;
        bits -= 8;
    }
    if (bits) code |= (*bp & ((1 << bits) - 1)) << r_off;
    d->offset += d->n_bits;
    return code;
}

// returns 0, or a message
static const char *do_uncompress(FILE *in, FILE *out) {
    int m1 = getc(in), m2 = getc(in), flags = getc(in);
    if (m1 != MAGIC1 || m2 != MAGIC2 || flags == EOF) return "not in compressed format";
    struct decoder d = {.in = in, .n_bits = 9, .maxcode = 511};
    d.maxbits = flags & 0x1f;
    int block_mode = flags & BLOCK_MODE;
    if (d.maxbits < 9 || d.maxbits > 16) return "compressed with more bits than can be handled";
    d.maxmaxcode = 1 << d.maxbits;
    d.free_ent = block_mode ? FIRST : 256;
    for (int i = 0; i < 256; i++) {
        prefix[i] = 0;
        suffix[i] = (unsigned char)i;
    }
    int32_t oldcode = getcode(&d), code;
    if (oldcode == -1) return NULL;
    if (oldcode > 255) return "corrupt input";
    int finchar = oldcode;
    putc(finchar, out);
    unsigned char *sp = stack;
    while ((code = getcode(&d)) > -1) {
        if (code == CLEAR && block_mode) {
            memset(prefix, 0, 256 * sizeof prefix[0]);
            d.clear_flg = 1;
            d.free_ent = FIRST - 1;
            if ((code = getcode(&d)) == -1) break;
        }
        int32_t incode = code;
        if (code >= d.free_ent) {
            if (code > d.free_ent) return "corrupt input";
            *sp++ = (unsigned char)finchar;
            code = oldcode;
        }
        while (code >= 256) {
            if (sp >= stack + sizeof stack - 1) return "corrupt input";
            *sp++ = suffix[code];
            code = prefix[code];
        }
        finchar = suffix[code];
        *sp++ = (unsigned char)finchar;
        while (sp > stack) putc(*--sp, out);
        if (d.free_ent < d.maxmaxcode) {
            prefix[d.free_ent] = (uint16_t)oldcode;
            suffix[d.free_ent] = (unsigned char)finchar;
            d.free_ent++;
        }
        oldcode = incode;
    }
    return ferror(in) ? strerror(errno) : NULL;
}

static void copy_attrs(const char *from, const char *to, const struct stat *st) {
    struct timespec ts[2] = {st->st_atim, st->st_mtim};
    utimensat(AT_FDCWD, to, ts, 0);
    if (chown(to, st->st_uid, st->st_gid) != 0) chown(to, (uid_t)-1, st->st_gid);
    chmod(to, st->st_mode & 07777);
    (void)from;
}

static void do_file(const char *name, int decompress) {
    char out_name[4096];
    size_t len = strlen(name);
    if (decompress) {
        if (len > 2 && strcmp(name + len - 2, ".Z") == 0) {
            snprintf(out_name, sizeof out_name, "%.*s", (int)len - 2, name);
        } else {
            snprintf(out_name, sizeof out_name, "%s", name);
        }
    } else {
        if (len > 2 && strcmp(name + len - 2, ".Z") == 0) {
            fprintf(stderr, "compress: %s: already has .Z suffix\n", name);
            status = status ? status : 1;
            if (status < 1) status = 1;
            return;
        }
        snprintf(out_name, sizeof out_name, "%s.Z", name);
    }
    char in_name[4096];
    snprintf(in_name, sizeof in_name, "%s", decompress ? (strcmp(out_name, name) == 0 ? "" : name) : name);
    if (decompress && !in_name[0]) snprintf(in_name, sizeof in_name, "%s.Z", name);
    FILE *in = fopen(in_name, "rb");
    if (!in) {
        fprintf(stderr, "compress: %s: %s\n", in_name, strerror(errno));
        status = 1;
        return;
    }
    struct stat st;
    fstat(fileno(in), &st);
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "compress: %s: not a regular file\n", in_name);
        fclose(in);
        status = 1;
        return;
    }
    if (cflag) {
        if (decompress) {
            const char *err = do_uncompress(in, stdout);
            if (err) {
                fprintf(stderr, "uncompress: %s: %s\n", in_name, err);
                status = 1;
            }
        } else {
            long long bin;
            long long bout = do_compress(in, stdout, &bin);
            if (bout < 0) {
                fprintf(stderr, "compress: %s: read error\n", in_name);
                status = 1;
            } else if (vflag) {
                fprintf(stderr, "%s: Compression: %.2f%%\n", in_name, bin ? 100.0 * (double)(bin - bout) / (double)bin : 0.0);
            }
        }
        fclose(in);
        return;
    }
    if (!fflag && access(out_name, F_OK) == 0) {
        if (isatty(0) && isatty(2)) {
            fprintf(stderr, "%s already exists; overwrite (y or n)? ", out_name);
            char ans[16] = "";
            if (!fgets(ans, sizeof ans, stdin) || (ans[0] != 'y' && ans[0] != 'Y')) {
                fprintf(stderr, "\tnot overwritten\n");
                fclose(in);
                if (!status) status = 1;
                return;
            }
        } else {
            fprintf(stderr, "compress: %s already exists\n", out_name);
            fclose(in);
            status = 1;
            return;
        }
    }
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.tmpXXXXXX", out_name);
    int fd = mkstemp(tmp);
    if (fd < 0) {
        fprintf(stderr, "compress: %s: %s\n", out_name, strerror(errno));
        fclose(in);
        status = 1;
        return;
    }
    FILE *out = fdopen(fd, "wb");
    long long bin = 0, bout = 0;
    const char *err = NULL;
    if (decompress) err = do_uncompress(in, out);
    else {
        bout = do_compress(in, out, &bin);
        if (bout < 0) err = "read error";
    }
    fclose(in);
    if (fclose(out) != 0 && !err) err = strerror(errno);
    if (err) {
        fprintf(stderr, "%s: %s: %s\n", decompress ? "uncompress" : "compress", in_name, err);
        unlink(tmp);
        status = 1;
        return;
    }
    if (!decompress && !fflag && bout >= bin) {
        if (vflag) fprintf(stderr, "%s: No compression -- unchanged\n", in_name);
        unlink(tmp);
        if (status == 0) status = 2;
        return;
    }
    copy_attrs(in_name, tmp, &st);
    if (rename(tmp, out_name) != 0) {
        fprintf(stderr, "compress: %s: %s\n", out_name, strerror(errno));
        unlink(tmp);
        status = 1;
        return;
    }
    unlink(in_name);
    if (vflag) {
        if (decompress) fprintf(stderr, "%s: -- replaced with %s\n", in_name, out_name);
        else
            fprintf(stderr, "%s: Compression: %.2f%% -- replaced with %s\n", in_name,
                    bin ? 100.0 * (double)(bin - bout) / (double)bin : 0.0, out_name);
    }
}

int main(int argc, char **argv) {
    const char *prog = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    int decompress = strcmp(prog, "uncompress") == 0, opt;
    while ((opt = getopt(argc, argv, decompress ? "cfv" : "b:cdfv")) != -1) {
        switch (opt) {
        case 'b': {
            char *end;
            long v = strtol(optarg, &end, 10);
            if (*end || v < 9 || v > 16) {
                fprintf(stderr, "compress: -b takes 9 to 16\n");
                return 1;
            }
            maxbits = (int)v;
            break;
        }
        case 'c': cflag = 1; break;
        case 'd': decompress = 1; break;
        case 'f': fflag = 1; break;
        case 'v': vflag = 1; break;
        default:
            if (decompress) fprintf(stderr, "usage: uncompress [-cfv] [file...]\n");
            else fprintf(stderr, "usage: compress [-cfv] [-b bits] [file...]\n");
            return 1;
        }
    }
    if (optind >= argc) {
        if (decompress) {
            const char *err = do_uncompress(stdin, stdout);
            if (err) {
                fprintf(stderr, "uncompress: %s\n", err);
                return 1;
            }
        } else {
            long long bin, bout = do_compress(stdin, stdout, &bin);
            if (bout < 0) return 1;
            if (vflag) fprintf(stderr, "Compression: %.2f%%\n", bin ? 100.0 * (double)(bin - bout) / (double)bin : 0.0);
            if (!fflag && bout >= bin && bin > 0) status = 2;
        }
        return fflush(stdout) ? 1 : status;
    }
    for (int i = optind; i < argc; i++) do_file(argv[i], decompress);
    if (fflush(stdout) != 0) return 1;
    return status;
}
