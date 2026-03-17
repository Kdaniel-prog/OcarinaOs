/*
 * hal/image/image.h — Unified image decoder API
 *
 * Decodes any supported format to a 32-bit ARGB8888 pixel buffer.
 * The caller must kfree(img.pixels) when done.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint32_t *pixels;   /* ARGB8888 — caller must kfree */
    uint32_t  width;
    uint32_t  height;
} image_t;

/* Return 0 on success, non-zero on error. */
int image_decode(const uint8_t *data, size_t size, image_t *out);

/* Per-format decoders (called by image_decode) */
int img_bmp_decode(const uint8_t *data, size_t size, image_t *out);
int img_tga_decode(const uint8_t *data, size_t size, image_t *out);
int img_qoi_decode(const uint8_t *data, size_t size, image_t *out);
int img_ppm_decode(const uint8_t *data, size_t size, image_t *out);
int img_ico_decode(const uint8_t *data, size_t size, image_t *out);
int img_png_decode(const uint8_t *data, size_t size, image_t *out);
int img_gif_decode(const uint8_t *data, size_t size, image_t *out);
int img_jpg_decode(const uint8_t *data, size_t size, image_t *out);
int img_svg_decode(const uint8_t *data, size_t size, image_t *out);
