// FILE: user/include/vos_dsp.h
// Shared kernel/userspace ioctl interface for /dev/dsp (VirtIO-sound PCM playback).

#pragma once

#include <stdint.h>

#define VOSDSP_FMT_U8    1U
#define VOSDSP_FMT_S16LE 2U
#define VOSDSP_FMT_S32LE 3U
#define VOSDSP_FMT_F32LE 4U

struct vos_dsp_params {
    uint32_t rate;         // Hz: 8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000
    uint32_t channels;     // 1 or 2
    uint32_t format;       // VOSDSP_FMT_*
    uint32_t period_bytes; // Period buffer size in bytes (<= 4096)
};

#define VOSDSP_SET_PARAMS 0x5620UL // arg: struct vos_dsp_params * (in/out)
#define VOSDSP_GET_PARAMS 0x5621UL // arg: struct vos_dsp_params * (out)
#define VOSDSP_DRAIN      0x5622UL // flush partial period and wait for playback queue to drain
#define VOSDSP_RESET      0x5623UL // stop playback and drop queued partial data

struct vos_dsp_volume {
    uint32_t volume; // 0..100 (percent; default 100)
    uint32_t mute;   // 0 = unmuted, 1 = muted (default 0)
};

#define VOSDSP_GET_VOLUME 0x5624UL // arg: struct vos_dsp_volume * (out)
#define VOSDSP_SET_VOLUME 0x5625UL // arg: struct vos_dsp_volume * (in/out)
