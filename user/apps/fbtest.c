// FILE: user/apps/fbtest.c
// Exercises /dev/fb0 and /dev/input/event* (Phase 20 step 1).
// Usage: fbtest info | modes | draw | cursor | input [seconds]

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../include/vos_fb.h"

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("  %s:%d: %s (errno=%d)\n", __func__, __LINE__, #cond, errno);      \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

static int fb_open(struct fb_var_screeninfo *var, struct fb_fix_screeninfo *fix)
{
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("fbtest: /dev/fb0");
        exit(1);
    }
    if (ioctl(fd, FBIOGET_VSCREENINFO, var) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, fix) != 0) {
        perror("fbtest: FBIOGET");
        exit(1);
    }
    return fd;
}

static int info(void)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    int fd = fb_open(&var, &fix);
    printf("%s: %ux%u, %u bpp, line %u bytes, %u bytes in all\n", fix.id, var.xres, var.yres,
           var.bits_per_pixel, fix.line_length, fix.smem_len);
    printf("red %u/%u green %u/%u blue %u/%u\n", var.red.offset, var.red.length, var.green.offset,
           var.green.length, var.blue.offset, var.blue.length);
    uint32_t want[2];
    if (ioctl(fd, VOSFB_DISPLAY_SIZE, want) == 0) {
        printf("display asks for %ux%u\n", want[0], want[1]);
    }
    close(fd);
    return 0;
}

static int modes(void)
{
    struct fb_var_screeninfo orig_var, v;
    struct fb_fix_screeninfo orig_fix;
    int fd = fb_open(&orig_var, &orig_fix);

    struct vosfb_modes m;
    memset(&m, 0, sizeof(m));
    CHECK(ioctl(fd, VOSFB_GET_MODES, &m) == 0);
    CHECK(m.count >= 2 && m.count <= VOSFB_MAX_MODES);
    CHECK((m.modes[0].flags & VOSFB_MODE_PREFERRED) != 0);

    uint32_t cur_hits = 0;
    uint32_t target_w = 0, target_h = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        CHECK(m.modes[i].width > 0 && m.modes[i].width <= 3840U);
        CHECK(m.modes[i].height > 0 && m.modes[i].height <= 2400U);
        for (uint32_t j = i + 1; j < m.count; j++) {
            CHECK(!(m.modes[i].width == m.modes[j].width &&
                    m.modes[i].height == m.modes[j].height));
        }
        if (m.modes[i].flags & VOSFB_MODE_CURRENT) {
            CHECK(m.modes[i].width == orig_var.xres && m.modes[i].height == orig_var.yres);
            cur_hits++;
        } else if (m.modes[i].width == 1024U && m.modes[i].height == 768U) {
            target_w = m.modes[i].width;
            target_h = m.modes[i].height;
        } else if (target_w == 0) {
            target_w = m.modes[i].width;
            target_h = m.modes[i].height;
        }
    }
    CHECK(cur_hits == 1 && target_w > 0 && target_h > 0);

    // Switch to the target mode and verify VOSFB_GET_MODES tracks CURRENT.
    v = orig_var;
    v.xres = target_w;
    v.yres = target_h;
    v.xres_virtual = target_w;
    v.yres_virtual = target_h;
    v.bits_per_pixel = 32;
    CHECK(ioctl(fd, FBIOPUT_VSCREENINFO, &v) == 0);
    CHECK(ioctl(fd, FBIOGET_VSCREENINFO, &v) == 0);
    CHECK(v.xres == target_w && v.yres == target_h);

    struct vosfb_modes m2;
    memset(&m2, 0, sizeof(m2));
    CHECK(ioctl(fd, VOSFB_GET_MODES, &m2) == 0);
    CHECK(m2.count == m.count);
    CHECK((m2.modes[0].flags & VOSFB_MODE_PREFERRED) != 0);
    CHECK(m2.modes[0].width == m.modes[0].width && m2.modes[0].height == m.modes[0].height);
    uint32_t cur_hits2 = 0;
    for (uint32_t i = 0; i < m2.count; i++) {
        if (m2.modes[i].flags & VOSFB_MODE_CURRENT) {
            CHECK(m2.modes[i].width == target_w && m2.modes[i].height == target_h);
            cur_hits2++;
        }
    }
    CHECK(cur_hits2 == 1);

    // Restore original mode.
    v = orig_var;
    v.bits_per_pixel = 32;
    CHECK(ioctl(fd, FBIOPUT_VSCREENINFO, &v) == 0);
    CHECK(ioctl(fd, FBIOGET_VSCREENINFO, &v) == 0);
    CHECK(v.xres == orig_var.xres && v.yres == orig_var.yres);

    memset(&m2, 0, sizeof(m2));
    CHECK(ioctl(fd, VOSFB_GET_MODES, &m2) == 0);
    CHECK((m2.modes[0].flags & VOSFB_MODE_PREFERRED) != 0);
    uint32_t cur_hits3 = 0;
    for (uint32_t i = 0; i < m2.count; i++) {
        if (m2.modes[i].flags & VOSFB_MODE_CURRENT) {
            CHECK(m2.modes[i].width == orig_var.xres && m2.modes[i].height == orig_var.yres);
            cur_hits3++;
        }
    }
    CHECK(cur_hits3 == 1);

    printf("modes: %u listed (preferred %ux%u, switched %ux%u and restored %ux%u)\n",
           m.count, m.modes[0].width, m.modes[0].height, target_w, target_h,
           orig_var.xres, orig_var.yres);
    close(fd);
    printf("[TEST] fbtest modes: PASS\n");
    return 0;
}

// Four quadrants, red, green, blue, and white, with a gray border one pixel wide.
static int draw(void)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    int fd = fb_open(&var, &fix);
    CHECK(var.bits_per_pixel == 32 && fix.line_length == var.xres * 4);
    CHECK(fix.smem_len >= fix.line_length * var.yres);
    uint8_t *fb = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(fb != MAP_FAILED);
    uint32_t w = var.xres, h = var.yres;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(fb + (size_t)y * fix.line_length);
        for (uint32_t x = 0; x < w; x++) {
            uint32_t c = y < h / 2 ? (x < w / 2 ? 0xff0000 : 0x00ff00) : (x < w / 2 ? 0x0000ff : 0xffffff);
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1) {
                c = 0x808080;
            }
            row[x] = c;
        }
    }
    // read() sees what the mapping wrote, and the mapping sees what write() wrote.
    uint32_t px = 0;
    size_t green = (size_t)(h / 4) * fix.line_length + (size_t)(3 * w / 4) * 4;
    CHECK(pread(fd, &px, 4, (off_t)green) == 4 && (px & 0xffffff) == 0x00ff00);
    uint32_t yellow = 0xffff00;
    size_t spot = (size_t)(h / 4) * fix.line_length + (size_t)(w / 4) * 4;
    CHECK(pwrite(fd, &yellow, 4, (off_t)spot) == 4 && *(uint32_t *)(fb + spot) == yellow);
    *(uint32_t *)(fb + spot) = 0xff0000;
    CHECK(ioctl(fd, FBIOPAN_DISPLAY, &var) == 0);
    CHECK(pread(fd, &px, 4, (off_t)fix.smem_len) == 0); // Past the end
    munmap(fb, fix.smem_len);
    close(fd);
    printf("FB=%ux%u\n", w, h);
    printf("[TEST] fbtest draw: PASS\n");
    return 0;
}

static int cursor(void)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    int fd = fb_open(&var, &fix);
    struct vosfb_cursor_image *img = calloc(1, sizeof(*img));
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x <= y; x++) { // A white arrow with a black edge
            img->pixels[y * VOSFB_CURSOR_SIZE + x] = (x == 0 || x == y || y == 15) ? 0xff000000 : 0xffffffff;
        }
    }
    CHECK(ioctl(fd, VOSFB_CURSOR_IMAGE, img) == 0);
    struct vosfb_cursor_pos pos = {100, 100, 1};
    CHECK(ioctl(fd, VOSFB_CURSOR_MOVE, &pos) == 0);
    pos.x = 200;
    CHECK(ioctl(fd, VOSFB_CURSOR_MOVE, &pos) == 0);
    pos.visible = 0;
    CHECK(ioctl(fd, VOSFB_CURSOR_MOVE, &pos) == 0);
    free(img);
    close(fd);
    printf("[TEST] fbtest cursor: PASS\n");
    return 0;
}

static int flushtimes(void)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    int fd = fb_open(&var, &fix);

    // Drain any boot-time flush entries first.
    struct vosfb_flush_times *ft = calloc(1, sizeof(*ft));
    CHECK(ft != NULL);
    CHECK(ioctl(fd, VOSFB_FLUSH_TIMES, ft) == 0);

    struct vosfb_flush f1 = {.x = 0, .y = 0, .w = 64, .h = 64, .flags = 0};
    struct vosfb_flush f2 = {.x = 0, .y = 0, .w = 128, .h = 64, .flags = 0};
    CHECK(ioctl(fd, VOSFB_FLUSH, &f1) == 0);
    CHECK(ioctl(fd, VOSFB_FLUSH, &f2) == 0);

    CHECK(ioctl(fd, VOSFB_FLUSH_TIMES, ft) == 0);
    CHECK(ft->count >= 2);
    int saw_f1 = 0, saw_f2 = 0;
    uint32_t prev_seq = 0;
    for (uint32_t i = 0; i < ft->count; i++) {
        const struct vosfb_flush_time *e = &ft->entries[i];
        CHECK(e->submit_ns > 0 && e->done_ns >= e->submit_ns);
        if (i > 0) {
            CHECK(e->seq > prev_seq);
        }
        prev_seq = e->seq;
        if (e->seq == f1.seq && e->pixels == 64U * 64U) saw_f1 = 1;
        if (e->seq == f2.seq && e->pixels == 128U * 64U) saw_f2 = 1;
    }
    CHECK(saw_f1 && saw_f2);

    // Second drain immediately returns zero entries.
    CHECK(ioctl(fd, VOSFB_FLUSH_TIMES, ft) == 0);
    CHECK(ft->count == 0);

    free(ft);
    close(fd);
    printf("[TEST] fbtest flushtimes: PASS\n");
    return 0;
}

static int flip(void)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    int fd = fb_open(&var, &fix);

    struct vosfb_flip q = {.flags = VOSFB_FLIP_QUERY};
    CHECK(ioctl(fd, VOSFB_FLIP, &q) == 0);
    CHECK(q.buffer == 0U || q.buffer == 1U);
    CHECK(q.buf_stride >= var.xres * var.yres * 4U);
    CHECK(fix.smem_len >= q.buf_stride * 2U);

    uint8_t *fb = mmap(NULL, (size_t)q.buf_stride * 2U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(fb != MAP_FAILED);

    struct vosfb_flush_times *ft = calloc(1, sizeof(*ft));
    CHECK(ft != NULL);
    CHECK(ioctl(fd, VOSFB_FLUSH_TIMES, ft) == 0);

    uint32_t orig_buf = q.buffer;
    uint32_t alt_buf = orig_buf ^ 1U;
    memset(fb + (size_t)alt_buf * q.buf_stride, 0x20, (size_t)var.xres * 64U * 4U);

    struct vosfb_flip f1 = {.buffer = alt_buf, .x = 0, .y = 0, .w = var.xres, .h = 64, .flags = 0};
    CHECK(ioctl(fd, VOSFB_FLIP, &f1) == 0);
    CHECK(f1.buffer == alt_buf && f1.seq > 0);

    CHECK(ioctl(fd, VOSFB_FLUSH_TIMES, ft) == 0);
    CHECK(ft->count >= 1);

    // Flip back to original buffer cleanly.
    struct vosfb_flip f2 = {.buffer = orig_buf, .x = 0, .y = 0, .w = 0, .h = 0, .flags = 0};
    CHECK(ioctl(fd, VOSFB_FLIP, &f2) == 0);
    CHECK(f2.buffer == orig_buf);

    free(ft);
    munmap(fb, (size_t)q.buf_stride * 2U);
    close(fd);
    printf("[TEST] fbtest flip: PASS\n");
    return 0;
}

static int has_bit(const uint8_t *bits, int n)
{
    return (bits[n / 8] >> (n % 8)) & 1;
}

// Report each device, then echo events until a key press and pointer motion have both
// arrived, or until `seconds` pass.
static int input(int seconds)
{
    struct pollfd fds[8];
    int n = 0;
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            break;
        }
        char name[128] = "";
        int version = 0;
        struct input_id id;
        uint8_t types[4] = {0}, keys[KEY_MAX / 8 + 1] = {0};
        CHECK(ioctl(fd, EVIOCGNAME(sizeof(name)), name) > 0);
        CHECK(ioctl(fd, EVIOCGVERSION, &version) == 0 && version == EV_VERSION);
        CHECK(ioctl(fd, EVIOCGID, &id) == 0);
        CHECK(ioctl(fd, EVIOCGBIT(0, sizeof(types)), types) >= 0);
        CHECK(ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0);
        CHECK(ioctl(fd, EVIOCGRAB, 1) == 0);
        printf("event%d: \"%s\" bus %#x%s%s%s\n", i, name, id.bustype, has_bit(types, EV_KEY) ? " keys" : "",
               has_bit(types, EV_REL) ? " rel" : "", has_bit(types, EV_ABS) ? " abs" : "");
        if (has_bit(types, EV_ABS)) {
            struct input_absinfo ax;
            CHECK(ioctl(fd, EVIOCGABS(ABS_X), &ax) == 0);
            printf("  ABS_X %d..%d\n", ax.minimum, ax.maximum);
        }
        fds[n++] = (struct pollfd){fd, POLLIN, 0};
    }
    CHECK(n > 0);
    printf("INPUT READY\n");
    fflush(stdout);
    int key = 0, abs = 0;
    time_t end = time(NULL) + seconds;
    while ((!key || !abs) && time(NULL) < end) {
        CHECK(poll(fds, (nfds_t)n, 1000) >= 0);
        for (int i = 0; i < n; i++) {
            struct input_event ev[16];
            ssize_t got;
            while ((got = read(fds[i].fd, ev, sizeof(ev))) > 0) {
                for (ssize_t k = 0; k < got / (ssize_t)sizeof(*ev); k++) {
                    if (ev[k].type == EV_SYN) {
                        continue;
                    }
                    printf("event%d: type %d code %d value %d\n", i, ev[k].type, ev[k].code, ev[k].value);
                    if (ev[k].type == EV_KEY && ev[k].code == KEY_A && ev[k].value == 1) {
                        uint8_t state[KEY_MAX / 8 + 1] = {0};
                        CHECK(ioctl(fds[i].fd, EVIOCGKEY(sizeof(state)), state) >= 0);
                        key = 1;
                    }
                    if (ev[k].type == EV_ABS && ev[k].code == ABS_X) {
                        abs = 1;
                    }
                }
            }
            CHECK(got < 0 && errno == EAGAIN);
        }
    }
    printf("[TEST] fbtest input: %s\n", key && abs ? "PASS" : "FAIL");
    return !(key && abs);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *cmd = argc > 1 ? argv[1] : "info";
    if (strcmp(cmd, "info") == 0) {
        return info();
    }
    if (strcmp(cmd, "modes") == 0) {
        return modes();
    }
    if (strcmp(cmd, "draw") == 0) {
        return draw();
    }
    if (strcmp(cmd, "cursor") == 0) {
        return cursor();
    }
    if (strcmp(cmd, "flushtimes") == 0) {
        return flushtimes();
    }
    if (strcmp(cmd, "flip") == 0) {
        return flip();
    }
    if (strcmp(cmd, "input") == 0) {
        return input(argc > 2 ? atoi(argv[2]) : 10);
    }
    fprintf(stderr, "usage: fbtest info | modes | draw | cursor | input [seconds]\n");
    return 2;
}
