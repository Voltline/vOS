// FILE: user/lib/vd_font_file.c
// Fonts loaded from TrueType and OpenType files with FreeType. Programs that call
// vd_font_open() link with -lvosdisplay -lfreetype.

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_DRIVER_H
#include FT_MODULE_H

#include "vd_text_impl.h"

static FT_Library library;

static int render_file(vd_font *f, vd_glyph *g)
{
    FT_Face face = f->source;
    FT_UInt index = FT_Get_Char_Index(face, g->cp);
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
        memcpy(g->alpha + (size_t)y * (size_t)g->width, bm->buffer + (ptrdiff_t)y * bm->pitch, (size_t)g->width);
    }
    return 1;
}

static void release_file(vd_font *f)
{
    FT_Done_Face(f->source);
}

vd_font *vd_font_open(const char *path, int pixel_size)
{
    if (pixel_size < 4 || pixel_size > 256) {
        errno = EINVAL;
        return NULL;
    }
    if (!library) {
        if (FT_Init_FreeType(&library) != 0) {
            errno = ENOMEM;
            return NULL;
        }
        // Enable stem darkening for crisp light-hinted strokes on both TrueType and CFF fonts.
        FT_Bool no_darkening = 0;
        FT_Property_Set(library, "autofitter", "no-stem-darkening", &no_darkening);
        FT_Property_Set(library, "cff", "no-stem-darkening", &no_darkening);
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
    vd_font *f = vd_font_new(render_file, release_file);
    if (!f) {
        FT_Done_Face(face);
        errno = ENOMEM;
        return NULL;
    }
    f->source = face;
    f->ascent = (int)((face->size->metrics.ascender + 32) >> 6);
    f->line_height = (int)((face->size->metrics.height + 32) >> 6);
    return f;
}
