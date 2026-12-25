// wshello - a C client of the vOS window server: a checkerboard window that reports events
//     wshello [--frames N]

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vos_display.h>

static vd_font *font;

static void draw(vd_window *w, int frame)
{
    uint32_t *px = vd_pixels(w);
    int width = vd_width(w), height = vd_height(w);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            int on = (((x + frame) / 16) + (y / 16)) & 1;
            px[y * width + x] = on ? 0x00c08030 : 0x00302010;
        }
    }
    char label[32];
    snprintf(label, sizeof(label), "C frame %d", frame);
    vd_draw_text(px, width, height, 8, height - 8 - vd_font_line_height(font), 0xffffff, font, label);
}

int main(int argc, char **argv)
{
    int frames = -1;
    if (argc == 3 && strcmp(argv[1], "--frames") == 0) {
        frames = atoi(argv[2]);
    }
    font = vd_font_builtin(2);
    vd_connection *c = vd_connect();
    if (!c) {
        perror("wshello: vd_connect");
        return 1;
    }
    int sw, sh;
    vd_screen_size(c, &sw, &sh);
    printf("WSC CONNECTED %dx%d\n", sw, sh);
    vd_window *w = vd_create_window(c, 256, 160, "wshello (C)");
    if (!w) {
        perror("wshello: vd_create_window");
        return 1;
    }
    int frame = 0;
    draw(w, frame);
    vd_present(w);
    vd_event ev;
    while (vd_next_event(c, &ev, -1) > 0) {
        if (ev.type == VD_FRAME) {
            if (frames >= 0 && ++frame >= frames) {
                break;
            }
            draw(w, frame);
            vd_present(w);
        } else if (ev.type == VD_CONFIGURE) {
            vd_resize(w, ev.width, ev.height);
            draw(w, frame);
            vd_present(w);
        } else if (ev.type == VD_KEY && ev.pressed) {
            printf("WSC KEY %d %d\n", ev.code, ev.ch);
        } else if (ev.type == VD_CLOSE) {
            break;
        }
    }
    printf("WSC DONE %d frames\n", frame);
    fflush(stdout);
    vd_disconnect(c);
    return 0;
}
