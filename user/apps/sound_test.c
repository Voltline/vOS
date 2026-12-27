// FILE: user/apps/sound_test.c
// Smoke test for /dev/mixer and /dev/dsp volume/mute ioctls and live concurrency (Phase 30 E1).

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <vos_dsp.h>

#define PI 3.14159265358979323846

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "sound_test:%d: FAIL: %s (errno=%d)\n", __LINE__, #cond,     \
                    errno);                                                              \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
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

int main(void)
{
    int mixer = open("/dev/mixer", O_RDWR | O_CLOEXEC);
    CHECK(mixer >= 0);

    struct vos_dsp_volume vol = {0, 0};
    CHECK(ioctl(mixer, VOSDSP_GET_VOLUME, &vol) == 0);
    CHECK(vol.volume == 100U && vol.mute == 0U);

    // Invalid volume (> 100) must be rejected with EINVAL.
    struct vos_dsp_volume bad = {101U, 0U};
    errno = 0;
    CHECK(ioctl(mixer, VOSDSP_SET_VOLUME, &bad) < 0 && errno == EINVAL);

    // Set volume via /dev/mixer and read back.
    vol.volume = 50U;
    vol.mute = 0U;
    CHECK(ioctl(mixer, VOSDSP_SET_VOLUME, &vol) == 0);
    CHECK(vol.volume == 50U && vol.mute == 0U);

    memset(&vol, 0, sizeof(vol));
    CHECK(ioctl(mixer, VOSDSP_GET_VOLUME, &vol) == 0);
    CHECK(vol.volume == 50U && vol.mute == 0U);

    // Open /dev/dsp while /dev/mixer is open; /dev/dsp sees the same volume.
    int dsp = open("/dev/dsp", O_WRONLY | O_CLOEXEC);
    CHECK(dsp >= 0);
    memset(&vol, 0, sizeof(vol));
    CHECK(ioctl(dsp, VOSDSP_GET_VOLUME, &vol) == 0);
    CHECK(vol.volume == 50U && vol.mute == 0U);

    struct vos_dsp_params p = {
        .rate = 44100U,
        .channels = 2U,
        .format = VOSDSP_FMT_S16LE,
        .period_bytes = 4096U,
    };
    CHECK(ioctl(dsp, VOSDSP_SET_PARAMS, &p) == 0);

    int16_t s16[2048];
    for (int i = 0; i < 1024; i++) {
        int16_t s = (int16_t)(sin(2.0 * PI * 440.0 * (double)i / 44100.0) * 12000.0);
        s16[i * 2] = s;
        s16[i * 2 + 1] = s;
    }
    CHECK(write_all(dsp, s16, sizeof(s16)) == 0);

    // Live concurrency check: adjust mute via /dev/mixer while /dev/dsp is actively streaming.
    vol.volume = 50U;
    vol.mute = 1U;
    CHECK(ioctl(mixer, VOSDSP_SET_VOLUME, &vol) == 0);
    CHECK(write_all(dsp, s16, sizeof(s16)) == 0);
    CHECK(ioctl(dsp, VOSDSP_DRAIN, 0) == 0);
    close(dsp);

    // Volume/mute must persist across /dev/dsp close.
    memset(&vol, 0, sizeof(vol));
    CHECK(ioctl(mixer, VOSDSP_GET_VOLUME, &vol) == 0);
    CHECK(vol.volume == 50U && vol.mute == 1U);

    // Exercise S16LE software gain path at 40% unmuted.
    vol.volume = 40U;
    vol.mute = 0U;
    CHECK(ioctl(mixer, VOSDSP_SET_VOLUME, &vol) == 0);

    dsp = open("/dev/dsp", O_WRONLY | O_CLOEXEC);
    CHECK(dsp >= 0);
    p.format = VOSDSP_FMT_S16LE;
    p.period_bytes = 4096U;
    CHECK(ioctl(dsp, VOSDSP_SET_PARAMS, &p) == 0);
    CHECK(write_all(dsp, s16, sizeof(s16)) == 0);
    CHECK(ioctl(dsp, VOSDSP_DRAIN, 0) == 0);
    close(dsp);

    // Restore default 100% unmuted.
    vol.volume = 100U;
    vol.mute = 0U;
    CHECK(ioctl(mixer, VOSDSP_SET_VOLUME, &vol) == 0);
    memset(&vol, 0, sizeof(vol));
    CHECK(ioctl(mixer, VOSDSP_GET_VOLUME, &vol) == 0);
    CHECK(vol.volume == 100U && vol.mute == 0U);
    close(mixer);

    printf("[TEST] sound_test: PASS\n");
    return 0;
}
