/*
 * hal/image/img_qoi.c — QOI decoder (https://qoiformat.org)
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

#define QOI_OP_RGB  0xFE
#define QOI_OP_RGBA 0xFF
#define QOI_OP_RUN  0xC0
#define QOI_OP_DIFF 0x40
#define QOI_OP_LUMA 0x80
#define QOI_OP_IDX  0x00

static uint32_t qoi_hash(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (uint32_t)(r*3 + g*5 + b*7 + a*11) % 64;
}

int img_qoi_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 14) return -1;
    uint32_t w = (uint32_t)(d[4]<<24|d[5]<<16|d[6]<<8|d[7]);
    uint32_t h = (uint32_t)(d[8]<<24|d[9]<<16|d[10]<<8|d[11]);
    if (w==0||h==0||w>8192||h>8192) return -1;

    uint32_t npx = w * h;
    uint32_t *px = (uint32_t*)kmalloc(npx * 4);
    if (!px) return -1;

    uint32_t cache[64] = {0};
    uint8_t  r=0, g=0, b=0, a=255;
    size_t   p = 14;
    uint32_t i = 0;

    while (i < npx && p < sz - 8) {
        uint8_t byte = d[p++];

        if (byte == QOI_OP_RGB) {
            if (p+2 >= sz) break;
            r=d[p++]; g=d[p++]; b=d[p++];
        } else if (byte == QOI_OP_RGBA) {
            if (p+3 >= sz) break;
            r=d[p++]; g=d[p++]; b=d[p++]; a=d[p++];
        } else if ((byte & 0xC0) == QOI_OP_RUN) {
            uint8_t run = (byte & 0x3F) + 1;
            uint32_t c = ((uint32_t)a<<24)|((uint32_t)r<<16)|((uint32_t)g<<8)|b;
            while (run-- && i < npx) px[i++] = c;
            cache[qoi_hash(r,g,b,a)] = c;
            continue;
        } else if ((byte & 0xC0) == QOI_OP_DIFF) {
            r += (uint8_t)(((byte >> 4) & 3) - 2);
            g += (uint8_t)(((byte >> 2) & 3) - 2);
            b += (uint8_t)(( byte       & 3) - 2);
        } else if ((byte & 0xC0) == QOI_OP_LUMA) {
            if (p >= sz) break;
            uint8_t b2 = d[p++];
            int dg = (byte & 0x3F) - 32;
            r += (uint8_t)(dg + ((b2 >> 4) & 0xF) - 8);
            g += (uint8_t)(dg);
            b += (uint8_t)(dg + (b2 & 0xF) - 8);
        } else { /* QOI_OP_IDX */
            uint32_t c = cache[byte & 0x3F];
            a=(uint8_t)(c>>24); r=(uint8_t)(c>>16); g=(uint8_t)(c>>8); b=(uint8_t)c;
        }

        uint32_t c = ((uint32_t)a<<24)|((uint32_t)r<<16)|((uint32_t)g<<8)|b;
        cache[qoi_hash(r,g,b,a)] = c;
        px[i++] = c;
    }

    out->pixels = px;
    out->width  = w;
    out->height = h;
    return 0;
}
