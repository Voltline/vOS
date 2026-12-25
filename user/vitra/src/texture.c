// texture.c - sampling for fragment shaders. A first version (nearest texel of level 0, repeat
// addressing) so that shaders link; Vitra V5 brings filtering, addressing modes, and mipmaps.
#include "internal.h"

#include <math.h>

static void texel(const vitra_texture *t, int x, int y, float out[4])
{
    const uint8_t *p = t->data + ((size_t)y * t->width + x) * t->bpp;
    switch (t->format) {
    case VITRA_FORMAT_BGRA8: out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; out[3] = p[3] / 255.0f; break;
    case VITRA_FORMAT_RGBA8: out[0] = p[0] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[2] / 255.0f; out[3] = p[3] / 255.0f; break;
    case VITRA_FORMAT_RG8: out[0] = p[0] / 255.0f; out[1] = p[1] / 255.0f; out[2] = 0.0f; out[3] = 1.0f; break;
    case VITRA_FORMAT_R8: out[0] = p[0] / 255.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f; break;
    default: out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f; break;
    }
}

void vitra_sample_quad(const vitra_texture *t, const vitra_sampler *s, const float u[4], const float v[4], float out[4][4])
{
    (void)s;
    for (int i = 0; i < 4; i++) {
        if (!t || t->samples != 1 || vt_format_is_depth(t->format)) { out[i][0] = out[i][1] = out[i][2] = 0.0f; out[i][3] = 1.0f; continue; }
        float fu = u[i] - floorf(u[i]), fv = v[i] - floorf(v[i]);
        int x = (int)(fu * t->width), y = (int)(fv * t->height);
        if (x >= t->width) x = t->width - 1;
        if (y >= t->height) y = t->height - 1;
        texel(t, x, y, out[i]);
    }
}
