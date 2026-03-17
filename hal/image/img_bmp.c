/*
 * hal/image/img_bmp.c — BMP decoder
 * Supports: 1/4/8/24/32-bit, BI_RGB and BI_BITFIELDS, top-down and bottom-up.
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

#define RL16(p) ((uint16_t)((p)[0] | ((p)[1]<<8)))
#define RL32(p) ((uint32_t)((p)[0]|((p)[1]<<8)|((p)[2]<<16)|((p)[3]<<24)))

static uint32_t mask_shift(uint32_t mask) {
    if (!mask) return 0;
    uint32_t s = 0;
    while (!(mask & 1)) { mask >>= 1; s++; }
    return s;
}
static uint32_t mask_bits(uint32_t mask) {
    uint32_t n = 0;
    while (mask & 1) { mask >>= 1; n++; }
    return n;
}
static uint8_t scale_channel(uint32_t val, uint32_t bits) {
    if (!bits) return 0;
    return (uint8_t)((val * 255) / ((1u << bits) - 1));
}

int img_bmp_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 54) return -1;
    uint32_t px_off  = RL32(d + 10);
    uint32_t dib_sz  = RL32(d + 14);
    int32_t  w       = (int32_t)RL32(d + 18);
    int32_t  h       = (int32_t)RL32(d + 22);
    uint16_t bpp     = RL16(d + 28);
    uint32_t compress= RL32(d + 30);
    if (w <= 0 || w > 8192 || h == 0 || h < -8192) return -1;

    int flip = 1;
    uint32_t height = (uint32_t)(h < 0 ? -h : h);
    if (h < 0) flip = 0;

    /* Bit masks */
    uint32_t rm = 0, gm = 0, bm = 0, am = 0;
    if (compress == 3 && sz >= 54 + 16) { /* BI_BITFIELDS */
        rm = RL32(d + 54); gm = RL32(d + 58); bm = RL32(d + 62);
        if (dib_sz >= 56 && sz >= 54 + 20) am = RL32(d + 66);
    } else if (bpp == 24) {
        rm = 0xFF0000; gm = 0xFF00; bm = 0xFF;
    } else if (bpp == 32) {
        rm = 0xFF0000; gm = 0xFF00; bm = 0xFF; am = 0xFF000000;
    } else if (bpp == 16) {
        rm = 0x7C00; gm = 0x03E0; bm = 0x001F;
    }

    uint32_t rs = mask_shift(rm), rb = mask_bits(rm >> rs);
    uint32_t gs = mask_shift(gm), gb = mask_bits(gm >> gs);
    uint32_t bs = mask_shift(bm), bb = mask_bits(bm >> bs);
    uint32_t as_ = mask_shift(am), ab = mask_bits(am >> as_);

    uint32_t n = (uint32_t)w * height;
    uint32_t *px = (uint32_t*)kmalloc(n * 4);
    if (!px) return -1;

    uint32_t row_bytes = (((uint32_t)w * bpp + 31) / 32) * 4;

    /* Palette for indexed modes */
    uint32_t pal[256] = {0};
    uint32_t pal_cnt = 0;
    if (bpp <= 8) {
        pal_cnt = 1u << bpp;
        uint32_t pal_off = 14 + dib_sz;
        for (uint32_t i = 0; i < pal_cnt && pal_off + 4 <= sz; i++, pal_off += 4) {
            uint8_t b2 = d[pal_off], g2 = d[pal_off+1], r2 = d[pal_off+2];
            pal[i] = 0xFF000000u | ((uint32_t)r2<<16) | ((uint32_t)g2<<8) | b2;
        }
    }

    for (uint32_t row = 0; row < height; row++) {
        uint32_t src_row = flip ? (height - 1 - row) : row;
        uint32_t src_off = px_off + src_row * row_bytes;
        uint32_t dst_off = row * (uint32_t)w;
        if (src_off + row_bytes > sz) { kfree(px); return -1; }
        const uint8_t *src = d + src_off;

        for (int32_t x = 0; x < w; x++) {
            uint32_t argb;
            if (bpp == 32 || bpp == 24) {
                uint32_t pv = (bpp == 32) ? RL32(src + x*4) :
                              ((uint32_t)src[x*3] | ((uint32_t)src[x*3+1]<<8) | ((uint32_t)src[x*3+2]<<16));
                uint8_t r2 = scale_channel((pv & rm) >> rs, rb);
                uint8_t g2 = scale_channel((pv & gm) >> gs, gb);
                uint8_t b2 = scale_channel((pv & bm) >> bs, bb);
                uint8_t a2 = am ? scale_channel((pv & am) >> as_, ab) : 0xFF;
                argb = ((uint32_t)a2<<24)|((uint32_t)r2<<16)|((uint32_t)g2<<8)|b2;
            } else if (bpp == 16) {
                uint16_t pv = (uint16_t)(src[x*2] | (src[x*2+1]<<8));
                uint8_t r2 = scale_channel((pv & rm) >> rs, rb);
                uint8_t g2 = scale_channel((pv & gm) >> gs, gb);
                uint8_t b2 = scale_channel((pv & bm) >> bs, bb);
                argb = 0xFF000000u|((uint32_t)r2<<16)|((uint32_t)g2<<8)|b2;
            } else if (bpp == 8) {
                argb = pal[src[x]];
            } else if (bpp == 4) {
                uint8_t idx = (x & 1) ? (src[x/2] & 0xF) : (src[x/2] >> 4);
                argb = pal[idx];
            } else { /* 1 */
                uint8_t idx = (src[x/8] >> (7 - (x & 7))) & 1;
                argb = pal[idx];
            }
            px[dst_off + (uint32_t)x] = argb;
        }
    }

    out->pixels = px;
    out->width  = (uint32_t)w;
    out->height = height;
    return 0;
}
