/*
 * hal/image/img_ppm.c — PPM/PGM/PBM decoder (P1–P6)
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

static int is_ws(uint8_t c)  { return c==' '||c=='\t'||c=='\r'||c=='\n'; }
static int is_dig(uint8_t c) { return c>='0'&&c<='9'; }

static size_t skip_ws_comments(const uint8_t *d, size_t p, size_t sz) {
    while (p < sz) {
        while (p < sz && is_ws(d[p])) p++;
        if (p < sz && d[p] == '#')
            while (p < sz && d[p] != '\n') p++;
        else break;
    }
    return p;
}

static size_t read_uint(const uint8_t *d, size_t p, size_t sz, uint32_t *val) {
    p = skip_ws_comments(d, p, sz);
    *val = 0;
    while (p < sz && is_dig(d[p])) *val = *val * 10 + (d[p++] - '0');
    return p;
}

int img_ppm_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 2 || d[0] != 'P') return -1;
    uint8_t type = d[1];
    if (type < '1' || type > '6') return -1;

    size_t p = 2;
    uint32_t w, h, maxval = 1;
    p = read_uint(d, p, sz, &w);
    p = read_uint(d, p, sz, &h);
    if (type != '1' && type != '4') p = read_uint(d, p, sz, &maxval);
    /* skip exactly one whitespace after header */
    if (p < sz && is_ws(d[p])) p++;

    if (w==0||h==0||w>8192||h>8192||maxval==0||maxval>65535) return -1;

    uint32_t npx = w * h;
    uint32_t *px = (uint32_t*)kmalloc(npx * 4);
    if (!px) return -1;

    for (uint32_t i = 0; i < npx; i++) {
        uint32_t r=0, g=0, b=0;
        if (type == '3') { /* ASCII RGB */
            uint32_t vr, vg, vb;
            p = read_uint(d, p, sz, &vr);
            p = read_uint(d, p, sz, &vg);
            p = read_uint(d, p, sz, &vb);
            r = vr * 255 / maxval;
            g = vg * 255 / maxval;
            b = vb * 255 / maxval;
        } else if (type == '2') { /* ASCII Gray */
            uint32_t v; p = read_uint(d, p, sz, &v);
            r = g = b = v * 255 / maxval;
        } else if (type == '1') { /* ASCII Bitmap */
            p = skip_ws_comments(d, p, sz);
            uint8_t bit = (p < sz) ? d[p++] : '0';
            r = g = b = (bit == '0') ? 255 : 0;
        } else if (type == '6') { /* Binary RGB */
            if (maxval <= 255) {
                if (p+2 >= sz) { kfree(px); return -1; }
                r = d[p]*255/maxval; g = d[p+1]*255/maxval; b = d[p+2]*255/maxval; p+=3;
            } else {
                if (p+5 >= sz) { kfree(px); return -1; }
                uint32_t rv=(uint32_t)((d[p]<<8)|d[p+1]);
                uint32_t gv=(uint32_t)((d[p+2]<<8)|d[p+3]);
                uint32_t bv=(uint32_t)((d[p+4]<<8)|d[p+5]);
                r=rv*255/maxval; g=gv*255/maxval; b=bv*255/maxval; p+=6;
            }
        } else if (type == '5') { /* Binary Gray */
            if (p >= sz) { kfree(px); return -1; }
            if (maxval <= 255) { r=g=b=d[p]*255/maxval; p++; }
            else { if(p+1>=sz){kfree(px);return -1;} uint32_t v=(uint32_t)((d[p]<<8)|d[p+1]); r=g=b=v*255/maxval; p+=2; }
        } else { /* type == '4': Binary Bitmap */
            uint32_t byte_idx = i / 8;
            uint8_t  bit_idx  = (uint8_t)(7 - (i % 8));
            if (p + byte_idx >= sz) { kfree(px); return -1; }
            uint8_t bit = (d[p + byte_idx] >> bit_idx) & 1;
            r = g = b = bit ? 0 : 255;
        }
        px[i] = 0xFF000000u | (r<<16) | (g<<8) | b;
    }

    out->pixels = px;
    out->width  = w;
    out->height = h;
    return 0;
}
