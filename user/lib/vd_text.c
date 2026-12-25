// FILE: user/lib/vd_text.c
// Text for the window server's clients: fonts, a glyph cache per font, UTF-8 decoding, and
// drawing with coverage blended into 0x00RRGGBB canvases. The vLang library (text.vl) calls
// these functions too, so both languages share one implementation. Fonts loaded from files
// (FreeType) are in vd_font_file.c, so programs that only use the built-in font need no FreeType.

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <vos_display.h>

#include "vd_font8x8.h"
#include "vd_text_impl.h"

vd_font *vd_font_new(int (*render)(vd_font *, vd_glyph *), void (*release)(vd_font *))
{
    vd_font *f = calloc(1, sizeof(*f));
    if (!f) {
        return NULL;
    }
    f->render = render;
    f->release = release;
    f->cache_size = 128;
    f->cache = calloc(f->cache_size, sizeof(vd_glyph));
    if (!f->cache) {
        free(f);
        return NULL;
    }
    return f;
}

// Renders one glyph into g (cp already set); false if the font has no such character.
static int render_builtin(vd_font *f, vd_glyph *g)
{
    if (g->cp < VD_FONT8X8_FIRST || g->cp > VD_FONT8X8_LAST) {
        return 0;
    }
    const unsigned char *rows = vd_font8x8[g->cp - VD_FONT8X8_FIRST];
    int s = f->scale;
    g->width = g->height = g->advance = 8 * s;
    g->left = 0;
    g->top = f->ascent;
    g->alpha = malloc((size_t)g->width * (size_t)g->height);
    if (!g->alpha) {
        return 0;
    }
    for (int y = 0; y < g->height; y++) {
        for (int x = 0; x < g->width; x++) {
            g->alpha[y * g->width + x] = (rows[y / s] >> (x / s)) & 1 ? 255 : 0;
        }
    }
    return 1;
}

vd_font *vd_font_builtin(int scale)
{
    if (scale < 1 || scale > 16) {
        errno = EINVAL;
        return NULL;
    }
    vd_font *f = vd_font_new(render_builtin, NULL);
    if (f) {
        f->scale = scale;
        f->ascent = 7 * scale; // The glyphs' bottom row is for descenders
        f->line_height = 8 * scale;
    }
    return f;
}

void vd_font_close(vd_font *f)
{
    if (!f) {
        return;
    }
    if (f->release) {
        f->release(f);
    }
    for (size_t i = 0; i < f->cache_size; i++) {
        free(f->cache[i].alpha);
    }
    free(f->cache);
    free(f);
}

int vd_font_line_height(vd_font *f)
{
    return f->line_height;
}

int vd_font_ascent(vd_font *f)
{
    return f->ascent;
}

static vd_glyph *slot(vd_glyph *cache, size_t size, uint32_t cp)
{
    size_t i = (cp * 2654435761u) & (size - 1);
    while (cache[i].cp != 0 && cache[i].cp != cp) {
        i = (i + 1) & (size - 1);
    }
    return &cache[i];
}

static int grow(vd_font *f)
{
    size_t size = f->cache_size * 2;
    vd_glyph *cache = calloc(size, sizeof(vd_glyph));
    if (!cache) {
        return 0;
    }
    for (size_t i = 0; i < f->cache_size; i++) {
        if (f->cache[i].cp != 0) {
            *slot(cache, size, f->cache[i].cp) = f->cache[i];
        }
    }
    free(f->cache);
    f->cache = cache;
    f->cache_size = size;
    return 1;
}

// The cached glyph for cp, rendering it on first use; '?' for characters the font lacks.
static vd_glyph *lookup(vd_font *f, uint32_t cp)
{
    if (cp == 0) {
        cp = 0xfffd;
    }
    vd_glyph *g = slot(f->cache, f->cache_size, cp);
    if (g->cp == cp) {
        return g;
    }
    if (2 * (f->cache_used + 2) > f->cache_size && !grow(f)) {
        return NULL; // Room for cp and a '?' that it may need
    }
    vd_glyph fresh = {.cp = cp};
    if (!f->render(f, &fresh)) {
        free(fresh.alpha);
        if (cp == '?') {
            return NULL;
        }
        vd_glyph *q = lookup(f, '?');
        if (!q) {
            return NULL;
        }
        fresh = *q;
        fresh.cp = cp;
        size_t n = (size_t)q->width * (size_t)q->height;
        fresh.alpha = malloc(n ? n : 1);
        if (!fresh.alpha) {
            return NULL;
        }
        memcpy(fresh.alpha, q->alpha, n);
    }
    g = slot(f->cache, f->cache_size, cp);
    *g = fresh;
    f->cache_used++;
    return g;
}

// Decodes one UTF-8 character at *s and advances past it; U+FFFD for malformed input.
static uint32_t next_char(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    int more = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : -1;
    if (more < 0) {
        *s = (const char *)p;
        return 0xfffd;
    }
    if (more > 0) {
        c &= 0x3fu >> more;
    }
    for (int i = 0; i < more; i++) {
        if ((*p & 0xc0) != 0x80) {
            *s = (const char *)p;
            return 0xfffd;
        }
        c = c << 6 | (*p++ & 0x3f);
    }
    *s = (const char *)p;
    static const uint32_t min[] = {0, 0x80, 0x800, 0x10000};
    if (c < min[more] || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) {
        return 0xfffd;
    }
    return c;
}

int vd_text_width(vd_font *f, const char *utf8)
{
    int widest = 0, x = 0;
    while (*utf8) {
        uint32_t c = next_char(&utf8);
        if (c == '\n') {
            x = 0;
            continue;
        }
        vd_glyph *g = lookup(f, c);
        x += g ? g->advance : 0;
        widest = x > widest ? x : widest;
    }
    return widest;
}

static void blend(uint32_t *px, uint32_t color, unsigned a)
{
    if (a == 255) {
        *px = color;
        return;
    }
    // Channel by channel: dividing packed red and blue together lets red's remainder spill into blue
    uint32_t d = *px, out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t c = (color >> shift) & 0xff, b = (d >> shift) & 0xff;
        out |= ((c * a + b * (255 - a) + 127) / 255) << shift;
    }
    *px = out;
}

static void draw_glyph(uint32_t *pixels, int width, int height, int gx, int gy, uint32_t color,
                       const vd_glyph *g)
{
    int x0 = gx < 0 ? 0 : gx, x1 = gx + g->width > width ? width : gx + g->width;
    int y0 = gy < 0 ? 0 : gy, y1 = gy + g->height > height ? height : gy + g->height;
    for (int py = y0; py < y1; py++) {
        const uint8_t *src = g->alpha + (py - gy) * g->width;
        uint32_t *dst = pixels + (size_t)py * (size_t)width;
        for (int px = x0; px < x1; px++) {
            unsigned a = src[px - gx];
            if (a) {
                blend(&dst[px], color, a);
            }
        }
    }
}

int vd_draw_glyph(uint32_t *pixels, int width, int height, int x, int y, uint32_t color,
                  vd_font *f, uint32_t cp)
{
    vd_glyph *g = lookup(f, cp);
    if (!g) {
        return x;
    }
    draw_glyph(pixels, width, height, x + g->left, y + f->ascent - g->top, color & 0xffffff, g);
    return x + g->advance;
}

int vd_draw_text(uint32_t *pixels, int width, int height, int x, int y, uint32_t color,
                 vd_font *f, const char *utf8)
{
    int pen = x;
    int baseline = y + f->ascent;
    color &= 0xffffff;
    while (*utf8) {
        uint32_t c = next_char(&utf8);
        if (c == '\n') {
            pen = x;
            baseline += f->line_height;
            continue;
        }
        vd_glyph *g = lookup(f, c);
        if (!g) {
            continue;
        }
        draw_glyph(pixels, width, height, pen + g->left, baseline - g->top, color, g);
        pen += g->advance;
    }
    return pen;
}
