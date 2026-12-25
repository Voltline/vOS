// FILE: user/apps/vplay.c
// Simple PCM/WAV player for vOS /dev/dsp (Phase 23 step H2).
// Usage:
//   vplay <file.wav>
//   vplay --tone [HZ] [MS]
//   vplay --write-wav <out.wav> [HZ] [MS]

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <vos_dsp.h>

#define DSP_PATH "/dev/dsp"
#define PI 3.14159265358979323846

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static int write_all(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int open_dsp(uint32_t rate, uint32_t channels, uint32_t format)
{
    int fd = open(DSP_PATH, O_WRONLY);
    if (fd < 0) {
        perror(DSP_PATH);
        return -1;
    }
    struct vos_dsp_params p = {
        .rate = rate,
        .channels = channels,
        .format = format,
        .period_bytes = 4096,
    };
    if (ioctl(fd, VOSDSP_SET_PARAMS, &p) < 0) {
        perror("VOSDSP_SET_PARAMS");
        close(fd);
        return -1;
    }
    return fd;
}

static int16_t *gen_sine_stereo(uint32_t rate, double hz, uint32_t ms, size_t *out_frames)
{
    size_t frames = (size_t)rate * ms / 1000;
    if (frames == 0) {
        frames = 1;
    }
    int16_t *pcm = (int16_t *)malloc(frames * 2 * sizeof(int16_t));
    if (!pcm) {
        return NULL;
    }
    for (size_t i = 0; i < frames; i++) {
        double t = (double)i / (double)rate;
        double env = 1.0;
        if (i < 128) {
            env = (double)i / 128.0;
        } else if (frames - i < 128) {
            env = (double)(frames - i) / 128.0;
        }
        int16_t s = (int16_t)(sin(2.0 * PI * hz * t) * 16000.0 * env);
        pcm[i * 2] = s;
        pcm[i * 2 + 1] = s;
    }
    *out_frames = frames;
    return pcm;
}

static int cmd_tone(double hz, uint32_t ms)
{
    size_t frames = 0;
    int16_t *pcm = gen_sine_stereo(44100, hz, ms, &frames);
    if (!pcm) {
        fprintf(stderr, "vplay: out of memory\n");
        return 1;
    }
    int fd = open_dsp(44100, 2, VOSDSP_FMT_S16LE);
    if (fd < 0) {
        free(pcm);
        return 1;
    }
    int rc = 0;
    if (write_all(fd, (const uint8_t *)pcm, frames * 4) < 0) {
        perror("vplay: write");
        rc = 1;
    } else if (ioctl(fd, VOSDSP_DRAIN, 0) < 0) {
        perror("VOSDSP_DRAIN");
        rc = 1;
    }
    close(fd);
    free(pcm);
    return rc;
}

static int cmd_write_wav(const char *path, double hz, uint32_t ms)
{
    size_t frames = 0;
    int16_t *pcm = gen_sine_stereo(44100, hz, ms, &frames);
    if (!pcm) {
        fprintf(stderr, "vplay: out of memory\n");
        return 1;
    }
    uint32_t data_bytes = (uint32_t)(frames * 4);
    uint8_t hdr[44];
    memcpy(hdr + 0, "RIFF", 4);
    wr_u32(hdr + 4, 36 + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    wr_u32(hdr + 16, 16);
    wr_u16(hdr + 20, 1);          // PCM
    wr_u16(hdr + 22, 2);          // stereo
    wr_u32(hdr + 24, 44100);      // sample rate
    wr_u32(hdr + 28, 44100 * 4);  // byte rate
    wr_u16(hdr + 32, 4);          // block align
    wr_u16(hdr + 34, 16);         // bits per sample
    memcpy(hdr + 36, "data", 4);
    wr_u32(hdr + 40, data_bytes);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror(path);
        free(pcm);
        return 1;
    }
    int rc = 0;
    if (write_all(fd, hdr, sizeof(hdr)) < 0 || write_all(fd, (const uint8_t *)pcm, data_bytes) < 0) {
        perror(path);
        rc = 1;
    }
    close(fd);
    free(pcm);
    return rc;
}

static int cmd_play_wav(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror(path);
        return 1;
    }
    uint8_t riff[12];
    if (read(fd, riff, 12) != 12 || memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "vplay: %s: not a RIFF/WAVE file\n", path);
        close(fd);
        return 1;
    }

    int have_fmt = 0;
    uint32_t rate = 0, channels = 0, format = 0, data_size = 0;
    int have_data = 0;

    while (!have_data) {
        uint8_t chdr[8];
        if (read(fd, chdr, 8) != 8) {
            break;
        }
        uint32_t csize = rd_u32(chdr + 4);
        if (memcmp(chdr, "fmt ", 4) == 0) {
            if (csize < 16) {
                fprintf(stderr, "vplay: short fmt chunk\n");
                close(fd);
                return 1;
            }
            uint8_t fmt[16];
            if (read(fd, fmt, 16) != 16) {
                fprintf(stderr, "vplay: truncated fmt chunk\n");
                close(fd);
                return 1;
            }
            uint16_t tag = rd_u16(fmt + 0);
            channels = rd_u16(fmt + 2);
            rate = rd_u32(fmt + 4);
            uint16_t bps = rd_u16(fmt + 14);
            if (tag == 1 && bps == 8) {
                format = VOSDSP_FMT_U8;
            } else if (tag == 1 && bps == 16) {
                format = VOSDSP_FMT_S16LE;
            } else if (tag == 1 && bps == 32) {
                format = VOSDSP_FMT_S32LE;
            } else if (tag == 3 && bps == 32) {
                format = VOSDSP_FMT_F32LE;
            } else {
                fprintf(stderr, "vplay: unsupported WAV format tag=%u bps=%u\n", tag, bps);
                close(fd);
                return 1;
            }
            if (csize > 16) {
                lseek(fd, (off_t)(csize - 16), SEEK_CUR);
            }
            have_fmt = 1;
        } else if (memcmp(chdr, "data", 4) == 0) {
            data_size = csize;
            have_data = 1;
        } else {
            off_t skip = (off_t)csize + (csize & 1);
            lseek(fd, skip, SEEK_CUR);
        }
    }

    if (!have_fmt || !have_data) {
        fprintf(stderr, "vplay: %s: missing fmt or data chunk\n", path);
        close(fd);
        return 1;
    }

    int dsp = open_dsp(rate, channels, format);
    if (dsp < 0) {
        close(fd);
        return 1;
    }

    uint8_t buf[4096];
    uint32_t left = data_size;
    int rc = 0;
    while (left > 0) {
        size_t want = left < sizeof(buf) ? left : sizeof(buf);
        ssize_t n = read(fd, buf, want);
        if (n <= 0) {
            break;
        }
        if (write_all(dsp, buf, (size_t)n) < 0) {
            perror("vplay: write");
            rc = 1;
            break;
        }
        left -= (uint32_t)n;
    }
    if (rc == 0 && ioctl(dsp, VOSDSP_DRAIN, 0) < 0) {
        perror("VOSDSP_DRAIN");
        rc = 1;
    }
    close(dsp);
    close(fd);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vplay <file.wav> | --tone [HZ] [MS] | --write-wav <out.wav> [HZ] [MS]\n");
        return 2;
    }
    if (strcmp(argv[1], "--tone") == 0) {
        double hz = argc >= 3 ? atof(argv[2]) : 440.0;
        uint32_t ms = argc >= 4 ? (uint32_t)atoi(argv[3]) : 250U;
        return cmd_tone(hz > 0 ? hz : 440.0, ms > 0 ? ms : 250U);
    }
    if (strcmp(argv[1], "--write-wav") == 0 && argc >= 3) {
        double hz = argc >= 4 ? atof(argv[3]) : 440.0;
        uint32_t ms = argc >= 5 ? (uint32_t)atoi(argv[4]) : 250U;
        return cmd_write_wav(argv[2], hz > 0 ? hz : 440.0, ms > 0 ? ms : 250U);
    }
    return cmd_play_wav(argv[1]);
}
