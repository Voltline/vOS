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

#define GLYPH_CACHE_MAX 4096 // glyphs kept per font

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
    if (f->cache_used >= GLYPH_CACHE_MAX) {
        // A long run of new characters (a CJK page): start the cache over rather than grow forever
        for (size_t i = 0; i < f->cache_size; i++) {
            free(f->cache[i].alpha);
        }
        memset(f->cache, 0, f->cache_size * sizeof(vd_glyph));
        f->cache_used = 0;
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
    if (f && f->text_width) {
        return f->text_width(f, utf8);
    }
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

// IEC 61966-2-1 sRGB to linear-light (0..65535) table for gamma-correct glyph blending.
static const uint16_t srgb_to_lin[256] = {
        0,    20,    40,    60,    80,    99,   119,   139,   159,   179,   199,   219,   241,   264,   288,   313,
      340,   367,   396,   427,   458,   491,   526,   562,   599,   637,   677,   718,   761,   805,   851,   898,
      947,   997,  1048,  1101,  1156,  1212,  1270,  1330,  1391,  1453,  1517,  1583,  1651,  1720,  1790,  1863,
     1937,  2013,  2090,  2170,  2250,  2333,  2418,  2504,  2592,  2681,  2773,  2866,  2961,  3058,  3157,  3258,
     3360,  3464,  3570,  3678,  3788,  3900,  4014,  4129,  4247,  4366,  4488,  4611,  4736,  4864,  4993,  5124,
     5257,  5392,  5530,  5669,  5810,  5953,  6099,  6246,  6395,  6547,  6700,  6856,  7014,  7174,  7335,  7500,
     7666,  7834,  8004,  8177,  8352,  8528,  8708,  8889,  9072,  9258,  9445,  9635,  9828, 10022, 10219, 10417,
    10619, 10822, 11028, 11235, 11446, 11658, 11873, 12090, 12309, 12530, 12754, 12980, 13209, 13440, 13673, 13909,
    14146, 14387, 14629, 14874, 15122, 15371, 15623, 15878, 16135, 16394, 16656, 16920, 17187, 17456, 17727, 18001,
    18277, 18556, 18837, 19121, 19407, 19696, 19987, 20281, 20577, 20876, 21177, 21481, 21787, 22096, 22407, 22721,
    23038, 23357, 23678, 24002, 24329, 24658, 24990, 25325, 25662, 26001, 26344, 26688, 27036, 27386, 27739, 28094,
    28452, 28813, 29176, 29542, 29911, 30282, 30656, 31033, 31412, 31794, 32179, 32567, 32957, 33350, 33745, 34143,
    34544, 34948, 35355, 35764, 36176, 36591, 37008, 37429, 37852, 38278, 38706, 39138, 39572, 40009, 40449, 40891,
    41337, 41785, 42236, 42690, 43147, 43606, 44069, 44534, 45002, 45473, 45947, 46423, 46903, 47385, 47871, 48359,
    48850, 49344, 49841, 50341, 50844, 51349, 51858, 52369, 52884, 53401, 53921, 54445, 54971, 55500, 56032, 56567,
    57105, 57646, 58190, 58737, 59287, 59840, 60396, 60955, 61517, 62082, 62650, 63221, 63795, 64372, 64952, 65535,
};

static unsigned lin_to_srgb_search(uint32_t v)
{
    unsigned lo = 0, hi = 255;
    while (lo < hi) {
        unsigned mid = (lo + hi) >> 1;
        if (srgb_to_lin[mid] < v) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo > 0 && v - srgb_to_lin[lo - 1] <= srgb_to_lin[lo] - v) {
        return lo - 1;
    }
    return lo;
}

// The search above for every linear value, built on first use (64 KiB), so blending a glyph
// pixel is three table reads per channel instead of eight search steps
static uint8_t lin_to_srgb_table[65536];
static volatile int lin_to_srgb_ready;

static unsigned lin_to_srgb(uint32_t v)
{
    if (!lin_to_srgb_ready) {
        for (uint32_t i = 0; i < 65536; i++) {
            lin_to_srgb_table[i] = (uint8_t)lin_to_srgb_search(i);
        }
        __atomic_store_n(&lin_to_srgb_ready, 1, __ATOMIC_RELEASE);
    }
    return lin_to_srgb_table[v];
}

static void blend(uint32_t *px, uint32_t color, unsigned a)
{
    if (a == 255) {
        *px = color;
        return;
    }
    // Blend in linear light, channel by channel, so antialiased stems keep uniform weight.
    uint32_t d = *px, out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t fg = srgb_to_lin[(color >> shift) & 0xff];
        uint32_t bg = srgb_to_lin[(d >> shift) & 0xff];
        uint32_t lin = (fg * a + bg * (255 - a) + 127) / 255;
        out |= lin_to_srgb(lin) << shift;
    }
    *px = out;
}

void vd_blend_glyph(uint32_t *pixels, int width, int height, int gx, int gy, uint32_t color,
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
    vd_blend_glyph(pixels, width, height, x + g->left, y + f->ascent - g->top, color & 0xffffff, g);
    return x + g->advance;
}

int vd_draw_text(uint32_t *pixels, int width, int height, int x, int y, uint32_t color,
                 vd_font *f, const char *utf8)
{
    if (f && f->draw_text) {
        return f->draw_text(pixels, width, height, x, y, color, f, utf8);
    }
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
        vd_blend_glyph(pixels, width, height, pen + g->left, baseline - g->top, color, g);
        pen += g->advance;
    }
    return pen;
}
