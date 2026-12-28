// vd_image.c - Native image decoding via libpng, libjpeg-turbo, and libwebp for vOS display clients.

#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>

#define VD_IMG_MAX_DIM 16384
#define VD_IMG_MAX_PIXELS (64ULL * 1024ULL * 1024ULL)

static int check_dims(int w, int h)
{
    if (w <= 0 || h <= 0 || w > VD_IMG_MAX_DIM || h > VD_IMG_MAX_DIM) {
        return 0;
    }
    if ((uint64_t)w * (uint64_t)h > VD_IMG_MAX_PIXELS) {
        return 0;
    }
    return 1;
}

static uint32_t pack_pixel(uint8_t r, uint8_t g, uint8_t b, uint8_t a, int keep_alpha)
{
    if (a == 255) {
        return keep_alpha ? ((0xffu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b)
                          : (((uint32_t)r << 16) | ((uint32_t)g << 8) | b);
    }
    uint32_t pr = ((uint32_t)r * a) / 255u;
    uint32_t pg = ((uint32_t)g * a) / 255u;
    uint32_t pb = ((uint32_t)b * a) / 255u;
    if (keep_alpha) {
        return ((uint32_t)a << 24) | (pr << 16) | (pg << 8) | pb;
    }
    uint32_t inv = 255u - a;
    return ((pr + inv) << 16) | ((pg + inv) << 8) | (pb + inv);
}

static int is_png(const uint8_t *d, size_t n)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    return n >= 8 && memcmp(d, sig, 8) == 0;
}

static int is_jpeg(const uint8_t *d, size_t n)
{
    return n >= 3 && d[0] == 0xff && d[1] == 0xd8 && d[2] == 0xff;
}

static int is_webp(const uint8_t *d, size_t n)
{
    return n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0;
}

struct png_mem_reader {
    const uint8_t *data;
    size_t len;
    size_t off;
};

static void png_read_mem(png_structp png, png_bytep out, png_size_t count)
{
    struct png_mem_reader *r = (struct png_mem_reader *)png_get_io_ptr(png);
    if (!r || r->off + count > r->len) {
        png_error(png, "truncated PNG");
        return;
    }
    memcpy(out, r->data + r->off, count);
    r->off += count;
}

static int decode_png(const uint8_t *data, size_t len, int keep_alpha,
                      int *out_w, int *out_h, uint32_t **out_px)
{
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) {
        return -1;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, NULL, NULL);
        return -1;
    }
    uint8_t *rgba = NULL;
    uint8_t **rows = NULL;
    uint32_t *px = NULL;
    if (setjmp(png_jmpbuf(png))) {
        free(px);
        free(rows);
        free(rgba);
        png_destroy_read_struct(&png, &info, NULL);
        return -1;
    }
    struct png_mem_reader reader = {data, len, 0};
    png_set_read_fn(png, &reader, png_read_mem);
    png_read_info(png, info);

    png_uint_32 pw = 0, ph = 0;
    int bit_depth = 0, color_type = 0;
    png_get_IHDR(png, info, &pw, &ph, &bit_depth, &color_type, NULL, NULL, NULL);
    if (!check_dims((int)pw, (int)ph)) {
        png_destroy_read_struct(&png, &info, NULL);
        return -1;
    }
    int w = (int)pw, h = (int)ph;
    if (bit_depth == 16) {
        png_set_strip_16(png);
    }
    if (color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) {
        png_set_expand_gray_1_2_4_to_8(png);
    }
    if (png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(png);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png, 0xff, PNG_FILLER_AFTER);
    }
    png_set_interlace_handling(png);
    png_read_update_info(png, info);

    size_t rowbytes = (size_t)w * 4;
    rgba = (uint8_t *)malloc(rowbytes * (size_t)h);
    rows = (uint8_t **)malloc(sizeof(uint8_t *) * (size_t)h);
    if (!rgba || !rows) {
        png_error(png, "oom");
    }
    for (int y = 0; y < h; y++) {
        rows[y] = rgba + (size_t)y * rowbytes;
    }
    png_read_image(png, rows);
    png_destroy_read_struct(&png, &info, NULL);
    free(rows);
    rows = NULL;

    px = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)w * (size_t)h);
    if (!px) {
        free(rgba);
        return -1;
    }
    size_t count = (size_t)w * (size_t)h;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *p = rgba + i * 4;
        px[i] = pack_pixel(p[0], p[1], p[2], p[3], keep_alpha);
    }
    free(rgba);
    *out_w = w;
    *out_h = h;
    *out_px = px;
    return 0;
}

struct vd_jpeg_err {
    struct jpeg_error_mgr pub;
    jmp_buf env;
};

static void vd_jpeg_error_exit(j_common_ptr cinfo)
{
    struct vd_jpeg_err *err = (struct vd_jpeg_err *)cinfo->err;
    longjmp(err->env, 1);
}

static int decode_jpeg(const uint8_t *data, size_t len, int keep_alpha,
                       int *out_w, int *out_h, uint32_t **out_px)
{
    struct jpeg_decompress_struct cinfo;
    struct vd_jpeg_err jerr;
    uint8_t *row = NULL;
    uint32_t *px = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = vd_jpeg_error_exit;
    if (setjmp(jerr.env)) {
        free(px);
        free(row);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, (const unsigned char *)data, (unsigned long)len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    if (!check_dims(w, h) || cinfo.output_components != 3) {
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    row = (uint8_t *)malloc((size_t)w * 3);
    px = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)w * (size_t)h);
    if (!row || !px) {
        free(px);
        free(row);
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    while ((int)cinfo.output_scanline < h) {
        int y = (int)cinfo.output_scanline;
        JSAMPROW ptr = row;
        jpeg_read_scanlines(&cinfo, &ptr, 1);
        uint32_t *dst = px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            dst[x] = pack_pixel(row[x * 3], row[x * 3 + 1], row[x * 3 + 2], 255, keep_alpha);
        }
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    free(row);
    *out_w = w;
    *out_h = h;
    *out_px = px;
    return 0;
}

static int decode_webp(const uint8_t *data, size_t len, int keep_alpha,
                       int *out_w, int *out_h, uint32_t **out_px)
{
    int w = 0, h = 0;
    if (!WebPGetInfo(data, len, &w, &h) || !check_dims(w, h)) {
        return -1;
    }
    uint8_t *rgba = WebPDecodeRGBA(data, len, &w, &h);
    if (!rgba) {
        return -1;
    }
    uint32_t *px = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)w * (size_t)h);
    if (!px) {
        WebPFree(rgba);
        return -1;
    }
    size_t count = (size_t)w * (size_t)h;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *p = rgba + i * 4;
        px[i] = pack_pixel(p[0], p[1], p[2], p[3], keep_alpha);
    }
    WebPFree(rgba);
    *out_w = w;
    *out_h = h;
    *out_px = px;
    return 0;
}

int vd_image_decode(const uint8_t *data, size_t len, int keep_alpha,
                    int *out_w, int *out_h, uint32_t **out_px)
{
    if (!data || len == 0 || !out_w || !out_h || !out_px) {
        return -1;
    }
    *out_w = 0;
    *out_h = 0;
    *out_px = NULL;
    if (is_png(data, len)) {
        return decode_png(data, len, keep_alpha, out_w, out_h, out_px);
    }
    if (is_jpeg(data, len)) {
        return decode_jpeg(data, len, keep_alpha, out_w, out_h, out_px);
    }
    if (is_webp(data, len)) {
        return decode_webp(data, len, keep_alpha, out_w, out_h, out_px);
    }
    return -2; // unsupported format (let caller try PPM/BMP)
}

void vd_image_free(uint32_t *px)
{
    free(px);
}

uint32_t *vd_image_decode_handle(const uint8_t *data, size_t len, int keep_alpha, int32_t *out_wh)
{
    if (!out_wh) {
        return NULL;
    }
    int w = 0, h = 0;
    uint32_t *px = NULL;
    if (vd_image_decode(data, len, keep_alpha, &w, &h, &px) != 0) {
        out_wh[0] = 0;
        out_wh[1] = 0;
        return NULL;
    }
    out_wh[0] = (int32_t)w;
    out_wh[1] = (int32_t)h;
    return px;
}

void vd_image_copy(const uint32_t *src, uint32_t *dst, size_t count)
{
    if (src && dst && count > 0) {
        memcpy(dst, src, count * sizeof(uint32_t));
    }
}
