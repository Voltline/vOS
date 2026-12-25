// FILE: user/apps/sdl_demo.c
// A small SDL2 program (Phase 20 step 2): squares bounce over a blue background, and key, text,
// and pointer events are echoed. Escape or q quits. It fills the screen, or with --window opens a
// window of that size (on the window server; on the framebuffer it sits in the corner).
// Usage: sdl_demo [--frames N] [--input SECONDS] [--window WIDTHxHEIGHT]

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BACKGROUND 0x20, 0x40, 0x80

int main(int argc, char **argv)
{
    int frames = -1;   // Run until quit
    int input_secs = 0; // With --input: stop once a key press and pointer motion have arrived
    int win_w = 0, win_h = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            input_secs = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--window") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &win_w, &win_h) != 2 || win_w < 1 || win_h < 1) {
                win_w = win_h = 0;
            }
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        printf("SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *win = win_w ? SDL_CreateWindow("sdl_demo", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, win_w,
                                               win_h, 0)
                            : SDL_CreateWindow("sdl_demo", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 640, 480,
                                               SDL_WINDOW_FULLSCREEN_DESKTOP);
    SDL_Renderer *ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE) : NULL;
    if (!ren) {
        printf("SDL window: %s\n", SDL_GetError());
        return 1;
    }
    int w, h;
    SDL_GetWindowSize(win, &w, &h);
    SDL_DisplayMode mode;
    SDL_GetCurrentDisplayMode(0, &mode);
    printf("SDL driver=%s window=%dx%d display=%dx%d\n", SDL_GetCurrentVideoDriver(), w, h, mode.w, mode.h);
    SDL_StartTextInput();

    struct { float x, y, dx, dy; Uint8 r, g, b; } sq[3] = {
        {50, 60, 3.0f, 2.0f, 255, 200, 0}, {300, 200, -2.5f, 3.5f, 0, 220, 120}, {600, 400, 4.0f, -2.0f, 230, 60, 60},
    };
    const int size = 80;
    for (int i = 0; i < 3; i++) { // Start inside a small window too
        if (sq[i].x + size >= w) sq[i].x = w > size ? (float)(w - size - 1) : 0;
        if (sq[i].y + size >= h) sq[i].y = h > size ? (float)(h - size - 1) : 0;
    }
    int got_key = 0, got_motion = 0, running = 1, frame = 0;
    Uint32 start = SDL_GetTicks();
    Uint32 deadline = start + (Uint32)input_secs * 1000;
    if (input_secs) {
        printf("SDL READY\n");
    }
    while (running && (frames < 0 || frame < frames)) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            switch (ev.type) {
            case SDL_QUIT:
                running = 0;
                break;
            case SDL_KEYDOWN:
                printf("SDL KEY %s down\n", SDL_GetKeyName(ev.key.keysym.sym));
                got_key |= ev.key.keysym.sym == SDLK_a;
                if (ev.key.keysym.sym == SDLK_ESCAPE || ev.key.keysym.sym == SDLK_q) {
                    running = 0;
                }
                break;
            case SDL_TEXTINPUT:
                printf("SDL TEXT %s\n", ev.text.text);
                break;
            case SDL_MOUSEMOTION:
                printf("SDL MOTION %d %d\n", ev.motion.x, ev.motion.y);
                got_motion |= ev.motion.x != 0 || ev.motion.y != 0; // Not the initial position
                break;
            case SDL_MOUSEBUTTONDOWN:
                printf("SDL BUTTON %d at %d %d\n", ev.button.button, ev.button.x, ev.button.y);
                break;
            }
        }
        if (input_secs && ((got_key && got_motion) || SDL_GetTicks() > deadline)) {
            break;
        }
        SDL_SetRenderDrawColor(ren, BACKGROUND, 255);
        SDL_RenderClear(ren);
        for (int i = 0; i < 3; i++) {
            sq[i].x += sq[i].dx;
            sq[i].y += sq[i].dy;
            if (sq[i].x < 0 || sq[i].x + size > w) sq[i].dx = -sq[i].dx;
            if (sq[i].y < 0 || sq[i].y + size > h) sq[i].dy = -sq[i].dy;
            SDL_Rect r = {(int)sq[i].x, (int)sq[i].y, size, size};
            SDL_SetRenderDrawColor(ren, sq[i].r, sq[i].g, sq[i].b, 255);
            SDL_RenderFillRect(ren, &r);
        }
        SDL_RenderPresent(ren);
        frame++;
    }
    Uint32 ms = SDL_GetTicks() - start;
    printf("SDL frames=%d fps=%.1f\n", frame, ms ? frame * 1000.0 / ms : 0.0);
    if (input_secs) {
        printf("SDL input: %s\n", got_key && got_motion ? "ok" : "missing");
    }
    // Leave the background in a corner, away from the squares, for the screenshot test.
    SDL_SetRenderDrawColor(ren, BACKGROUND, 255);
    SDL_RenderClear(ren);
    SDL_RenderPresent(ren);
    printf("SDL DONE\n");
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
