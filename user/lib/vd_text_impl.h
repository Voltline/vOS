// FILE: user/lib/vd_text_impl.h
// What vd_text.c (the engine and the built-in font) and vd_font_file.c (FreeType) share.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vos_display.h>

typedef struct vd_glyph {
    uint32_t cp;         // 0 marks an empty slot
    int width, height;   // Of the coverage bitmap
    int left, top;       // From the pen position to the bitmap's top-left corner (top is up)
    int advance;
    uint8_t *alpha;      // width * height coverage values, 0..255
} vd_glyph;

struct vd_font {
    // Fills in g (g->cp is set) with a malloc'ed bitmap; 0 if the font lacks the character
    int (*render)(vd_font *f, vd_glyph *g);
    void (*release)(vd_font *f);  // Frees what the font's source holds, or NULL
    int (*text_width)(vd_font *f, const char *utf8);
    int (*draw_text)(uint32_t *pixels, int width, int height, int x, int y, uint32_t color,
                     vd_font *f, const char *utf8);
    void *source;                 // Such as a FreeType face set
    int scale;                    // Of the built-in font
    int ascent, line_height;
    vd_glyph *cache;              // Open addressing, a power of two in size, at most half full
    size_t cache_size, cache_used;
};

vd_font *vd_font_new(int (*render)(vd_font *, vd_glyph *), void (*release)(vd_font *));
void vd_blend_glyph(uint32_t *pixels, int width, int height, int gx, int gy, uint32_t color,
                    const vd_glyph *g);
