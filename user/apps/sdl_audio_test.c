// FILE: user/apps/sdl_audio_test.c
// Smoke test for SDL2's vosdsp audio driver over /dev/dsp (Phase 23 step H2).

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <SDL.h>

#define PI 3.14159265358979323846

int main(void)
{
    if (SDL_Init(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "sdl_audio_test: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    const char *drv = SDL_GetCurrentAudioDriver();
    if (!drv || strcmp(drv, "vosdsp") != 0) {
        fprintf(stderr, "sdl_audio_test: expected driver vosdsp, got %s\n", drv ? drv : "(null)");
        SDL_Quit();
        return 1;
    }

    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = 44100;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 1024;
    want.callback = NULL;

    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (dev == 0) {
        fprintf(stderr, "sdl_audio_test: SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    const int frames = 44100 / 5; // 200 ms
    int16_t pcm[frames * 2];
    for (int i = 0; i < frames; i++) {
        double t = (double)i / 44100.0;
        int16_t s = (int16_t)(sin(2.0 * PI * 660.0 * t) * 14000.0);
        pcm[i * 2] = s;
        pcm[i * 2 + 1] = s;
    }

    if (SDL_QueueAudio(dev, pcm, sizeof(pcm)) != 0) {
        fprintf(stderr, "sdl_audio_test: SDL_QueueAudio failed: %s\n", SDL_GetError());
        SDL_CloseAudioDevice(dev);
        SDL_Quit();
        return 1;
    }
    SDL_PauseAudioDevice(dev, 0);

    for (int i = 0; i < 60 && SDL_GetQueuedAudioSize(dev) > 0; i++) {
        SDL_Delay(20);
    }
    SDL_Delay(120);
    SDL_CloseAudioDevice(dev);
    SDL_Quit();

    printf("[TEST] sdl_audio: PASS (driver=%s)\n", drv);
    return 0;
}
