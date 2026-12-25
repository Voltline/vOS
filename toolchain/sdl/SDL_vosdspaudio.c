/*
  SDL2 audio driver for vOS /dev/dsp (VirtIO-sound PCM playback).
*/
#include "../../SDL_internal.h"

#ifdef SDL_AUDIO_DRIVER_VOSDSP

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vos_dsp.h>

#include "SDL_audio.h"
#include "../SDL_audio_c.h"
#include "SDL_vosdspaudio.h"

struct SDL_PrivateAudioData {
    int fd;
    Uint8 *mixbuf;
    int mixlen;
};

static int VOSDSP_OpenDevice(_THIS, const char *devname)
{
    struct vos_dsp_params params;
    SDL_AudioFormat fmt;
    Uint32 dsp_fmt = 0;

    (void)devname;
    this->hidden = (struct SDL_PrivateAudioData *)SDL_calloc(1, sizeof(*this->hidden));
    if (!this->hidden) {
        return SDL_OutOfMemory();
    }
    this->hidden->fd = open("/dev/dsp", O_WRONLY | O_CLOEXEC);
    if (this->hidden->fd < 0) {
        return SDL_SetError("vosdsp: cannot open /dev/dsp: %s", strerror(errno));
    }

    for (fmt = SDL_FirstAudioFormat(this->spec.format); fmt && !dsp_fmt; fmt = SDL_NextAudioFormat()) {
        switch (fmt) {
        case AUDIO_U8:    dsp_fmt = VOSDSP_FMT_U8; break;
        case AUDIO_S16LSB: dsp_fmt = VOSDSP_FMT_S16LE; break;
        case AUDIO_S32LSB: dsp_fmt = VOSDSP_FMT_S32LE; break;
        case AUDIO_F32LSB: dsp_fmt = VOSDSP_FMT_F32LE; break;
        default: break;
        }
    }
    if (!dsp_fmt) {
        fmt = AUDIO_S16LSB;
        dsp_fmt = VOSDSP_FMT_S16LE;
    }
    this->spec.format = fmt;
    if (this->spec.channels > 2) {
        this->spec.channels = 2;
    }
    if (this->spec.channels < 1) {
        this->spec.channels = 1;
    }

    SDL_zero(params);
    params.rate = (Uint32)this->spec.freq;
    params.channels = (Uint32)this->spec.channels;
    params.format = dsp_fmt;
    params.period_bytes = 4096;
    if (ioctl(this->hidden->fd, VOSDSP_SET_PARAMS, &params) < 0) {
        /* Fallback to 44100 Hz stereo S16LE if caller requested an unsupported rate. */
        params.rate = 44100;
        params.channels = 2;
        params.format = VOSDSP_FMT_S16LE;
        params.period_bytes = 4096;
        if (ioctl(this->hidden->fd, VOSDSP_SET_PARAMS, &params) < 0) {
            return SDL_SetError("vosdsp: VOSDSP_SET_PARAMS failed: %s", strerror(errno));
        }
        this->spec.freq = 44100;
        this->spec.channels = 2;
        this->spec.format = AUDIO_S16LSB;
    }

    this->hidden->mixlen = (int)params.period_bytes;
    this->spec.samples = (Uint16)(params.period_bytes / ((SDL_AUDIO_BITSIZE(this->spec.format) / 8) * this->spec.channels));
    SDL_CalculateAudioSpec(&this->spec);
    this->hidden->mixlen = (int)this->spec.size;

    this->hidden->mixbuf = (Uint8 *)SDL_malloc((size_t)this->hidden->mixlen);
    if (!this->hidden->mixbuf) {
        return SDL_OutOfMemory();
    }
    SDL_memset(this->hidden->mixbuf, this->spec.silence, (size_t)this->hidden->mixlen);
    return 0;
}

static Uint8 *VOSDSP_GetDeviceBuf(_THIS)
{
    return this->hidden->mixbuf;
}

static void VOSDSP_PlayDevice(_THIS)
{
    const Uint8 *buf = this->hidden->mixbuf;
    int left = this->hidden->mixlen;
    while (left > 0) {
        ssize_t n = write(this->hidden->fd, buf, (size_t)left);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        buf += n;
        left -= (int)n;
    }
}

static void VOSDSP_CloseDevice(_THIS)
{
    if (this->hidden) {
        if (this->hidden->fd >= 0) {
            (void)ioctl(this->hidden->fd, VOSDSP_DRAIN, 0);
            close(this->hidden->fd);
        }
        SDL_free(this->hidden->mixbuf);
        SDL_free(this->hidden);
        this->hidden = NULL;
    }
}

static SDL_bool VOSDSP_Init(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = VOSDSP_OpenDevice;
    impl->GetDeviceBuf = VOSDSP_GetDeviceBuf;
    impl->PlayDevice = VOSDSP_PlayDevice;
    impl->CloseDevice = VOSDSP_CloseDevice;
    impl->OnlyHasDefaultOutputDevice = SDL_TRUE;
    return SDL_TRUE;
}

AudioBootStrap VOSDSP_bootstrap = {
    "vosdsp", "vOS /dev/dsp audio driver", VOSDSP_Init, SDL_FALSE
};

#endif
