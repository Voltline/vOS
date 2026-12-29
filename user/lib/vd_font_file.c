// FILE: user/lib/vd_font_file.c
// Fonts loaded from TrueType and OpenType files with FreeType + HarfBuzz shaping and fallback.
// Programs that call vd_font_open() link with -lvosdisplay -lharfbuzz -lfreetype.

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_DRIVER_H
#include FT_MODULE_H
#include FT_TRUETYPE_TABLES_H

#include <hb.h>
#include <hb-ft.h>

#include "vd_text_impl.h"

#define VD_MAX_FACES 4
#define VD_GID_CACHE_MAX 4096

static FT_Library library;

typedef struct vd_face_entry {
    FT_Face face;
    hb_font_t *hb;
} vd_face_entry;

typedef struct vd_gid_glyph {
    uint32_t key; // ((face_idx + 1) << 24) | (gid & 0x00ffffffu); 0 means empty
    vd_glyph g;
} vd_gid_glyph;

typedef struct vd_font_data {
    int pixel_size;
    int nfaces;
    vd_face_entry faces[VD_MAX_FACES];
    hb_buffer_t *buf;
    vd_gid_glyph *gid_cache;
    size_t gid_size, gid_used;
    int defaults_pending;   // the default fallback faces open at the first character the font lacks
    int cjk_elsewhere;      // MiSans with another chinese_font: Chinese from the fallbacks first
    const char *path;       // the primary face's file, so it is not added again as a fallback
} vd_font_data;

static void open_default_fallbacks(vd_font *f);

static int ensure_ft(void)
{
    if (library) {
        return 1;
    }
    if (FT_Init_FreeType(&library) != 0) {
        errno = ENOMEM;
        return 0;
    }
    // Enable stem darkening for crisp light-hinted strokes on both TrueType and CFF fonts.
    FT_Bool no_darkening = 0;
    FT_Property_Set(library, "autofitter", "no-stem-darkening", &no_darkening);
    FT_Property_Set(library, "cff", "no-stem-darkening", &no_darkening);
    return 1;
}

static int render_gid(FT_Face face, FT_UInt index, vd_glyph *g)
{
    if (index == 0 || FT_Load_Glyph(face, index, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT) != 0) {
        return 0;
    }
    FT_GlyphSlot slot = face->glyph;
    FT_Bitmap *bm = &slot->bitmap;
    if (bm->pixel_mode != FT_PIXEL_MODE_GRAY && bm->rows != 0) {
        return 0;
    }
    g->width = (int)bm->width;
    g->height = (int)bm->rows;
    g->left = slot->bitmap_left;
    g->top = slot->bitmap_top;
    g->advance = (int)((slot->advance.x + 32) >> 6);
    size_t n = (size_t)g->width * (size_t)g->height;
    g->alpha = malloc(n ? n : 1);
    if (!g->alpha) {
        return 0;
    }
    for (int y = 0; y < g->height; y++) {
        memcpy(g->alpha + (size_t)y * (size_t)g->width, bm->buffer + (ptrdiff_t)y * bm->pitch,
               (size_t)g->width);
    }
    return 1;
}

static vd_gid_glyph *gid_slot(vd_gid_glyph *cache, size_t size, uint32_t key)
{
    size_t i = (key * 2654435761u) & (size - 1);
    while (cache[i].key != 0 && cache[i].key != key) {
        i = (i + 1) & (size - 1);
    }
    return &cache[i];
}

static int gid_grow(vd_font_data *d)
{
    size_t size = d->gid_size * 2;
    vd_gid_glyph *cache = calloc(size, sizeof(vd_gid_glyph));
    if (!cache) {
        return 0;
    }
    for (size_t i = 0; i < d->gid_size; i++) {
        if (d->gid_cache[i].key != 0) {
            *gid_slot(cache, size, d->gid_cache[i].key) = d->gid_cache[i];
        }
    }
    free(d->gid_cache);
    d->gid_cache = cache;
    d->gid_size = size;
    return 1;
}

static vd_glyph *lookup_gid(vd_font_data *d, int face_idx, uint32_t gid)
{
    if (gid == 0 || face_idx < 0 || face_idx >= d->nfaces) {
        return NULL;
    }
    uint32_t key = (((uint32_t)face_idx + 1u) << 24) | (gid & 0x00ffffffu);
    vd_gid_glyph *e = gid_slot(d->gid_cache, d->gid_size, key);
    if (e->key == key) {
        return &e->g;
    }
    if (d->gid_used >= VD_GID_CACHE_MAX) {
        for (size_t i = 0; i < d->gid_size; i++) {
            free(d->gid_cache[i].g.alpha);
        }
        memset(d->gid_cache, 0, d->gid_size * sizeof(vd_gid_glyph));
        d->gid_used = 0;
    }
    if (2 * (d->gid_used + 2) > d->gid_size && !gid_grow(d)) {
        return NULL;
    }
    vd_glyph fresh = {.cp = gid};
    if (!render_gid(d->faces[face_idx].face, (FT_UInt)gid, &fresh)) {
        free(fresh.alpha);
        return NULL;
    }
    e = gid_slot(d->gid_cache, d->gid_size, key);
    e->key = key;
    e->g = fresh;
    d->gid_used++;
    return &e->g;
}

static int is_cjk(uint32_t cp);

// The chinese_font setting's choices (chinese_font below)
#define CJK_HARMONYOS 0
#define CJK_NEO_XIHEI 1
#define CJK_MISANS 2
static int chinese_font(void);

// The k-th face to try for cp: in order, except that a font whose Chinese is to come from the
// chinese_font setting (cjk_elsewhere) tries its own face last for Chinese
static int face_order(vd_font_data *d, uint32_t cp, int k)
{
    if (!d->cjk_elsewhere || d->nfaces < 2 || !is_cjk(cp)) {
        return k;
    }
    return k + 1 < d->nfaces ? k + 1 : 0;
}

static int find_face_for_cp(vd_font *f, uint32_t cp, FT_UInt *out_gid)
{
    vd_font_data *d = (vd_font_data *)f->source;
    if (d->defaults_pending && cp >= 0x80 &&
        (FT_Get_Char_Index(d->faces[0].face, cp) == 0 || (d->cjk_elsewhere && is_cjk(cp)))) {
        open_default_fallbacks(f);
    }
    for (int k = 0; k < d->nfaces; k++) {
        int i = face_order(d, cp, k);
        FT_UInt gid = FT_Get_Char_Index(d->faces[i].face, cp);
        if (gid != 0) {
            if (out_gid) {
                *out_gid = gid;
            }
            return i;
        }
    }
    if (out_gid) {
        *out_gid = 0;
    }
    return 0;
}

// Decodes one UTF-8 character at *s and advances past it; U+FFFD for malformed input.
static uint32_t next_utf8(const char **s)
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
        c = (c << 6) | (*p++ & 0x3f);
    }
    *s = (const char *)p;
    static const uint32_t min[] = {0, 0x80, 0x800, 0x10000};
    if (c < min[more] || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) {
        return 0xfffd;
    }
    return c;
}

// Used by vd_draw_glyph() (e.g. vterm cell rendering): searches primary and fallback faces.
static int render_file(vd_font *f, vd_glyph *g)
{
    vd_font_data *d = (vd_font_data *)f->source;
    FT_UInt index = 0;
    int fi = find_face_for_cp(f, g->cp, &index);
    if (index == 0) {
        return 0;
    }
    return render_gid(d->faces[fi].face, index, g);
}

static int is_shared_punct(uint32_t cp);

static int shape_run(vd_font_data *d, int face_idx, const char *run, size_t len,
                     uint32_t *pixels, int width, int height, int pen_x, int baseline,
                     uint32_t color, int draw)
{
    if (len == 0 || face_idx < 0 || face_idx >= d->nfaces) {
        return pen_x;
    }
    hb_buffer_t *buf = d->buf;
    hb_buffer_reset(buf);
    hb_buffer_add_utf8(buf, run, (int)len, 0, (int)len);
    hb_buffer_guess_segment_properties(buf);
    // In a Chinese face, the shared punctuation (is_shared_punct) is here because it is in
    // Chinese text: it takes the face's full-width forms
    hb_feature_t features[16];
    unsigned int nfeatures = 0;
    if (FT_Get_Char_Index(d->faces[face_idx].face, 0x4e00) != 0) {
        const char *q = run;
        while (q < run + len && nfeatures < 16) {
            const char *at = q;
            uint32_t cp = next_utf8(&q);
            if (is_shared_punct(cp)) {
                features[nfeatures].tag = HB_TAG('f', 'w', 'i', 'd');
                features[nfeatures].value = 1;
                features[nfeatures].start = (unsigned int)(at - run);
                features[nfeatures].end = (unsigned int)(q - run);
                nfeatures++;
            }
        }
    }
    hb_shape(d->faces[face_idx].hb, buf, nfeatures ? features : NULL, nfeatures);

    unsigned int count = 0;
    hb_glyph_info_t *info = hb_buffer_get_glyph_infos(buf, &count);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(buf, &count);

    int x = pen_x;
    for (unsigned int i = 0; i < count; i++) {
        uint32_t gid = info[i].codepoint;
        int xoff = (int)((pos[i].x_offset + 32) >> 6);
        int yoff = (int)((pos[i].y_offset + 32) >> 6);
        int xadv = (int)((pos[i].x_advance + 32) >> 6);
        if (draw && pixels) {
            vd_glyph *g = lookup_gid(d, face_idx, gid);
            if (g) {
                vd_blend_glyph(pixels, width, height, x + xoff + g->left,
                               baseline - yoff - g->top, color, g);
            }
        }
        x += xadv;
    }
    return x;
}

static void open_default_fallbacks(vd_font *f);

// Chinese, Japanese and Korean text: ideographs, kana, hangul, CJK punctuation, full-width forms
static int is_cjk(uint32_t cp)
{
    return (cp >= 0x2e80 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7af) ||
           (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xfe30 && cp <= 0xfe4f) ||
           (cp >= 0xff00 && cp <= 0xffef) || (cp >= 0x20000 && cp <= 0x3ffff);
}

// Punctuation that Latin and Chinese fonts both have, but draw differently: curly quotes, the
// middle dot, dashes and the ellipsis. In Chinese text they take the Chinese font's shapes, which
// are full width and centred; elsewhere the font's own.
static int is_shared_punct(uint32_t cp)
{
    switch (cp) {
    case 0x00b7: case 0x2014: case 0x2015: case 0x2018: case 0x2019: case 0x201c: case 0x201d:
    case 0x2026: case 0x2e3a: case 0x2e3b:
        return 1;
    default:
        return 0;
    }
}

// Whether the next character that is neither a space nor shared punctuation is CJK
static int next_strong_is_cjk(const char *p)
{
    while (*p) {
        uint32_t cp = next_utf8(&p);
        if (cp == '\n') {
            return 0;
        }
        if (cp == ' ' || cp == '\t' || is_shared_punct(cp)) {
            continue;
        }
        return is_cjk(cp);
    }
    return 0;
}

// The face for cp in Chinese text: the first face that has both it and Chinese, else -1
static int cjk_face_for(vd_font *f, uint32_t cp)
{
    vd_font_data *d = (vd_font_data *)f->source;
    if (d->defaults_pending) {
        open_default_fallbacks(f);
    }
    for (int k = 0; k < d->nfaces; k++) {
        int i = face_order(d, 0x4e00, k);
        if (FT_Get_Char_Index(d->faces[i].face, 0x4e00) != 0 && FT_Get_Char_Index(d->faces[i].face, cp) != 0) {
            return i;
        }
    }
    return -1;
}

static int shape_text(vd_font *f, uint32_t *pixels, int width, int height, int x, int y,
                      uint32_t color, const char *utf8, int draw)
{
    vd_font_data *d = (vd_font_data *)f->source;
    int pen = x;
    int widest = 0;
    int baseline = y + f->ascent;
    color &= 0xffffff;

    const char *p = utf8;
    const char *run_start = p;
    int run_face = -1;
    int after_cjk = 0;      // the last character that was not a space or shared punctuation was CJK
    // A closing quote takes the font of the quote it closes, so a pair always matches: -1 none
    // open, 0 the open one is in the font's own shape, 1 in the Chinese font's
    int open_double = -1;
    int open_single = -1;

    while (*p) {
        const char *char_start = p;
        uint32_t cp = next_utf8(&p);
        if (cp == '\n') {
            if (run_face >= 0 && char_start > run_start) {
                pen = shape_run(d, run_face, run_start, (size_t)(char_start - run_start),
                                pixels, width, height, pen, baseline, color, draw);
            }
            if (pen - x > widest) {
                widest = pen - x;
            }
            pen = x;
            baseline += f->line_height;
            run_start = p;
            run_face = -1;
            after_cjk = 0;
            open_double = -1;
            open_single = -1;
            continue;
        }
        int fi = -1;
        if (is_shared_punct(cp)) {
            int chinese = after_cjk || next_strong_is_cjk(p);
            if (cp == 0x201c) {
                open_double = chinese;
            } else if (cp == 0x2018) {
                open_single = chinese;
            } else if (cp == 0x201d && open_double >= 0) {
                chinese = open_double;
                open_double = -1;
            } else if (cp == 0x2019 && open_single >= 0) {
                chinese = open_single;
                open_single = -1;
            }
            if (chinese) {
                fi = cjk_face_for(f, cp);
            }
        } else if (cp != ' ' && cp != '\t') {
            after_cjk = is_cjk(cp);
        }
        if (fi < 0) {
            fi = find_face_for_cp(f, cp, NULL);
        }
        if (run_face < 0) {
            run_face = fi;
            run_start = char_start;
        } else if (fi != run_face) {
            pen = shape_run(d, run_face, run_start, (size_t)(char_start - run_start),
                            pixels, width, height, pen, baseline, color, draw);
            run_face = fi;
            run_start = char_start;
        }
    }
    if (run_face >= 0 && p > run_start) {
        pen = shape_run(d, run_face, run_start, (size_t)(p - run_start),
                        pixels, width, height, pen, baseline, color, draw);
    }
    if (pen - x > widest) {
        widest = pen - x;
    }
    return draw ? pen : widest;
}

static int file_text_width(vd_font *f, const char *utf8)
{
    return shape_text(f, NULL, 0, 0, 0, 0, 0, utf8, 0);
}

static int file_draw_text(uint32_t *pixels, int width, int height, int x, int y, uint32_t color,
                          vd_font *f, const char *utf8)
{
    return shape_text(f, pixels, width, height, x, y, color, utf8, 1);
}

static void release_file(vd_font *f)
{
    vd_font_data *d = (vd_font_data *)f->source;
    if (!d) {
        return;
    }
    if (d->buf) {
        hb_buffer_destroy(d->buf);
    }
    for (int i = 0; i < d->nfaces; i++) {
        if (d->faces[i].hb) {
            hb_font_destroy(d->faces[i].hb);
        }
        if (d->faces[i].face) {
            FT_Done_Face(d->faces[i].face);
        }
    }
    for (size_t i = 0; i < d->gid_size; i++) {
        free(d->gid_cache[i].g.alpha);
    }
    free(d->gid_cache);
    free((void *)d->path);
    free(d);
}

int vd_font_add_fallback(vd_font *f, const char *path)
{
    if (!f || !path || !f->source || f->render != render_file) {
        return -1;
    }
    vd_font_data *d = (vd_font_data *)f->source;
    if (d->nfaces >= VD_MAX_FACES) {
        return -1;
    }
    FT_Face face;
    if (FT_New_Face(library, path, 0, &face) != 0) {
        return -1;
    }
    if (FT_Set_Pixel_Sizes(face, 0, (FT_UInt)d->pixel_size) != 0) {
        FT_Done_Face(face);
        return -1;
    }
    hb_font_t *hb = hb_ft_font_create_referenced(face);
    if (!hb) {
        FT_Done_Face(face);
        return -1;
    }
    d->faces[d->nfaces].face = face;
    d->faces[d->nfaces].hb = hb;
    d->nfaces++;
    return 0;
}

vd_font *vd_font_open(const char *path, int pixel_size)
{
    if (pixel_size < 4 || pixel_size > 256) {
        errno = EINVAL;
        return NULL;
    }
    if (!ensure_ft()) {
        return NULL;
    }
    FT_Face face;
    FT_Error err = FT_New_Face(library, path, 0, &face);
    if (err != 0) {
        errno = err == FT_Err_Cannot_Open_Resource ? ENOENT : EINVAL;
        return NULL;
    }
    if (FT_Set_Pixel_Sizes(face, 0, (FT_UInt)pixel_size) != 0) {
        FT_Done_Face(face);
        errno = EINVAL;
        return NULL;
    }
    hb_font_t *hb = hb_ft_font_create_referenced(face);
    hb_buffer_t *buf = hb_buffer_create();
    vd_font_data *d = calloc(1, sizeof(*d));
    vd_gid_glyph *gid_cache = calloc(128, sizeof(vd_gid_glyph));
    if (!hb || !buf || !d || !gid_cache) {
        if (hb) hb_font_destroy(hb);
        if (buf) hb_buffer_destroy(buf);
        free(gid_cache);
        free(d);
        FT_Done_Face(face);
        errno = ENOMEM;
        return NULL;
    }
    d->pixel_size = pixel_size;
    d->faces[0].face = face;
    d->faces[0].hb = hb;
    d->nfaces = 1;
    d->buf = buf;
    d->gid_cache = gid_cache;
    d->gid_size = 128;

    vd_font *f = vd_font_new(render_file, release_file);
    if (!f) {
        hb_buffer_destroy(buf);
        hb_font_destroy(hb);
        FT_Done_Face(face);
        free(gid_cache);
        free(d);
        errno = ENOMEM;
        return NULL;
    }
    f->source = d;
    f->text_width = file_text_width;
    f->draw_text = file_draw_text;
    f->ascent = (int)((face->size->metrics.ascender + 32) >> 6);
    f->line_height = (int)((face->size->metrics.height + 32) >> 6);

    d->path = strdup(path);
    d->defaults_pending = d->path != NULL;
    d->cjk_elsewhere = strstr(path, "/fonts/misans/") != NULL && chinese_font() != CJK_MISANS;
    return f;
}

// The Chinese font, the chinese_font setting: "harmonyos" for HarmonyOS Sans SC, "neo-xihei" for
// LXGW Neo XiHei, else MiSans, the interface font. Read once per program from the system's
// desktop.conf, then the user's.

static void read_chinese_font(const char *path, int *choice)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (isspace((unsigned char)*p)) {
            p++;
        }
        if (strncmp(p, "chinese_font", 12) != 0) {
            continue;
        }
        p += 12;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p != '=') {
            continue;
        }
        p++;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        *choice = strncmp(p, "neo-xihei", 9) == 0   ? CJK_NEO_XIHEI
                  : strncmp(p, "harmonyos", 9) == 0 ? CJK_HARMONYOS
                                                    : CJK_MISANS;
    }
    fclose(fp);
}

static int chinese_font(void)
{
    static int choice = -1;
    if (choice < 0) {
        choice = CJK_MISANS;
        read_chinese_font("/etc/vos/desktop.conf", &choice);
        const char *home = getenv("HOME");
        if (home && *home) {
            char path[512];
            snprintf(path, sizeof(path), "%s/.config/vos/desktop.conf", home);
            read_chinese_font(path, &choice);
        }
    }
    return choice;
}

// The Chinese face for a primary face: MiSans or HarmonyOS Sans in the weight nearest the
// primary's (Regular, Medium from 500, Semibold or Bold from 600), or LXGW Neo XiHei, which has
// one weight
static const char *chinese_face_for(FT_Face primary)
{
    if (chinese_font() == CJK_NEO_XIHEI) {
        return "/usr/share/fonts/lxgw-neo-xihei/LXGWNeoXiHei.ttf";
    }
    int weight = (primary->style_flags & FT_STYLE_FLAG_BOLD) ? 700 : 400;
    TT_OS2 *os2 = (TT_OS2 *)FT_Get_Sfnt_Table(primary, FT_SFNT_OS2);
    if (os2 && os2->usWeightClass > 0) {
        weight = os2->usWeightClass;
    }
    if (chinese_font() == CJK_MISANS) {
        return weight >= 600   ? "/usr/share/fonts/misans/MiSans-Semibold.ttf"
               : weight >= 500 ? "/usr/share/fonts/misans/MiSans-Medium.ttf"
                               : "/usr/share/fonts/misans/MiSans-Regular.ttf";
    }
    if (weight >= 600) {
        return "/usr/share/fonts/harmonyos-sans/HarmonyOS_Sans_SC_Bold.ttf";
    }
    if (weight >= 500) {
        return "/usr/share/fonts/harmonyos-sans/HarmonyOS_Sans_SC_Medium.ttf";
    }
    return "/usr/share/fonts/harmonyos-sans/HarmonyOS_Sans_SC_Regular.ttf";
}

// The default fallback chain, Chinese (chinese_face_for) then broad Unicode (DejaVu Sans), after
// any fallbacks the program added. Opened only when the text needs a character the font lacks:
// most text is Latin, and opening the CJK face costs time and memory in every program.
static void open_default_fallbacks(vd_font *f)
{
    vd_font_data *d = (vd_font_data *)f->source;
    const char *const defaults[] = {
        chinese_face_for(d->faces[0].face),
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    };
    d->defaults_pending = 0;
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        if (strcmp(d->path, defaults[i]) != 0) {
            (void)vd_font_add_fallback(f, defaults[i]);
        }
    }
}
