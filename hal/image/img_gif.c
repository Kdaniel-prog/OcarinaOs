/*
 * hal/image/img_gif.c — GIF87a/GIF89a decoder
 * Decodes first frame only. Supports LZW compression, local/global palettes.
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

static void *gif_memset(void *p, int v, size_t n) {
    uint8_t *b=(uint8_t*)p; while(n--) *b++=(uint8_t)v; return p;
}

#define GIF_MAX_CODE 4096

typedef struct {
    int  prefix[GIF_MAX_CODE];
    uint8_t suffix[GIF_MAX_CODE];
    int  len[GIF_MAX_CODE];
} lzw_dict_t;

static uint8_t *lzw_decode(const uint8_t *sub, size_t sub_len, int min_code_size, size_t *out_sz) {
    int clear   = 1 << min_code_size;
    int eoi     = clear + 1;
    int code_sz = min_code_size + 1;
    int next    = eoi + 1;
    int mask    = (1 << code_sz) - 1;

    lzw_dict_t *dict = (lzw_dict_t*)kmalloc(sizeof(lzw_dict_t));
    if (!dict) return (void*)0;

    /* Output buffer — heuristic pre-alloc */
    size_t cap = sub_len * 4 + 64;
    uint8_t *buf = (uint8_t*)kmalloc(cap);
    if (!buf) { kfree(dict); return (void*)0; }
    size_t len = 0;

    uint8_t stack[GIF_MAX_CODE];
    int stk_top = 0;

    /* bit reader */
    size_t bit_pos = 0;
    int prev = -1;

#define READ_BITS(n) ({ \
    int _v = 0; \
    for (int _i = 0; _i < (n); _i++) { \
        size_t _bp = bit_pos >> 3; \
        uint8_t _byte = (_bp < sub_len) ? sub[_bp] : 0; \
        _v |= ((_byte >> (bit_pos & 7)) & 1) << _i; \
        bit_pos++; \
    } _v; })

    for (;;) {
        int code = READ_BITS(code_sz);
        if (code == eoi) break;
        if (code == clear) {
            code_sz = min_code_size + 1;
            mask    = (1 << code_sz) - 1;
            next    = eoi + 1;
            prev    = -1;
            continue;
        }

        int entry = code;
        if (code >= next) {
            /* code not in dict yet — must equal next */
            if (prev < 0 || code != next) { kfree(buf); kfree(dict); return (void*)0; }
            /* entry = prev + first byte of prev */
            stack[stk_top++] = (uint8_t)(dict->suffix[prev < clear ? prev : dict->suffix[prev]]);
            entry = prev;
        }

        /* push entry's string onto stack */
        while (entry >= clear) {
            stack[stk_top++] = dict->suffix[entry];
            entry = dict->prefix[entry];
            if (stk_top >= GIF_MAX_CODE) { kfree(buf); kfree(dict); return (void*)0; }
        }
        uint8_t first = (uint8_t)entry;
        stack[stk_top++] = first;

        /* flush stack to output */
        while (stk_top > 0) {
            if (len >= cap) {
                cap *= 2;
                uint8_t *nb = (uint8_t*)kmalloc(cap);
                if (!nb) { kfree(buf); kfree(dict); return (void*)0; }
                gif_memset(nb, 0, cap);
                for (size_t k=0;k<len;k++) nb[k]=buf[k];
                kfree(buf); buf = nb;
            }
            buf[len++] = stack[--stk_top];
        }

        if (next < GIF_MAX_CODE && prev >= 0) {
            dict->prefix[next] = prev;
            dict->suffix[next] = first;
            dict->len[next]    = (prev < clear ? 1 : dict->len[prev]) + 1;
            next++;
            if (next > mask && code_sz < 12) {
                code_sz++;
                mask = (1 << code_sz) - 1;
            }
        }
        prev = code;
    }
#undef READ_BITS
    kfree(dict);
    *out_sz = len;
    return buf;
}

int img_gif_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 13) return -1;
    if (d[0]!='G'||d[1]!='I'||d[2]!='F') return -1;

    uint16_t lw  = (uint16_t)(d[6]|(d[7]<<8));
    uint16_t lh  = (uint16_t)(d[8]|(d[9]<<8));
    uint8_t  packed = d[10];
    int has_gct = (packed >> 7) & 1;
    int gct_sz  = has_gct ? (2 << (packed & 7)) : 0;

    uint32_t gpal[256]; gif_memset(gpal,0,sizeof(gpal));
    if (has_gct) {
        size_t off = 13;
        for (int i = 0; i < gct_sz && off+2 < sz; i++, off+=3)
            gpal[i] = 0xFF000000u|((uint32_t)d[off]<<16)|((uint32_t)d[off+1]<<8)|d[off+2];
    }

    /* Scan for image descriptor */
    size_t p = 13 + (size_t)gct_sz * 3;
    uint32_t ix=0, iy=0, iw=lw, ih=lh;
    uint32_t lpal[256]; gif_memset(lpal,0,sizeof(lpal));
    uint32_t *active_pal = gpal;
    int transparent_idx = -1;

    while (p < sz) {
        uint8_t sep = d[p++];
        if (sep == 0x3B) break; /* trailer */
        if (sep == 0x21) { /* extension */
            if (p >= sz) break;
            uint8_t label = d[p++];
            if (label == 0xF9 && p < sz) { /* Graphic Control */
                uint8_t bsz = d[p++];
                if (bsz >= 4 && p+3 < sz) {
                    uint8_t gce_packed = d[p];
                    if ((gce_packed & 1) && (gce_packed>>2)&7)
                        transparent_idx = d[p+3];
                    p += bsz;
                    while (p < sz && d[p]) { p += d[p] + 1; }
                    if (p < sz) p++; /* block terminator */
                } else { while(p<sz&&d[p]){p+=d[p]+1;} if(p<sz)p++; }
            } else { /* skip sub-blocks */
                while (p < sz && d[p]) { p += d[p]+1; }
                if (p < sz) p++;
            }
            continue;
        }
        if (sep != 0x2C) { /* skip unknown */
            while (p < sz && d[p]) { p+=d[p]+1; }
            if (p<sz) p++;
            continue;
        }
        /* Image descriptor */
        if (p+9 > sz) break;
        ix = (uint32_t)(d[p]|(d[p+1]<<8)); p+=2;
        iy = (uint32_t)(d[p]|(d[p+1]<<8)); p+=2;
        iw = (uint32_t)(d[p]|(d[p+1]<<8)); p+=2;
        ih = (uint32_t)(d[p]|(d[p+1]<<8)); p+=2;
        uint8_t img_packed = d[p++];
        int has_lct = (img_packed >> 7) & 1;
        int lct_sz  = has_lct ? (2 << (img_packed & 7)) : 0;
        if (has_lct) {
            for (int i = 0; i < lct_sz && p+2 < sz; i++, p+=3)
                lpal[i] = 0xFF000000u|((uint32_t)d[p]<<16)|((uint32_t)d[p+1]<<8)|d[p+2];
            active_pal = lpal;
        } else active_pal = gpal;
        break;
    }

    if (iw==0||ih==0) return -1;

    /* Read LZW min code size */
    if (p >= sz) return -1;
    int min_code_size = d[p++];
    if (min_code_size < 2 || min_code_size > 11) return -1;

    /* Collect sub-blocks into contiguous buffer */
    size_t sub_cap = iw * ih + 4096;
    uint8_t *sub = (uint8_t*)kmalloc(sub_cap);
    if (!sub) return -1;
    size_t sub_len = 0;
    while (p < sz && d[p]) {
        uint8_t bsz = d[p++];
        if (p + bsz > sz) break;
        if (sub_len + bsz < sub_cap) {
            for (uint8_t k=0;k<bsz;k++) sub[sub_len++]=d[p+k];
        }
        p += bsz;
    }

    size_t idx_len = 0;
    uint8_t *indices = lzw_decode(sub, sub_len, min_code_size, &idx_len);
    kfree(sub);
    if (!indices) return -1;

    uint32_t npx = (uint32_t)lw * lh;
    uint32_t *px = (uint32_t*)kmalloc(npx * 4);
    if (!px) { kfree(indices); return -1; }
    /* fill with transparent black by default */
    gif_memset(px, 0, npx * 4);

    for (uint32_t y = 0; y < ih && iy+y < lh; y++) {
        for (uint32_t x = 0; x < iw && ix+x < lw; x++) {
            uint32_t src_i = y * iw + x;
            uint32_t dst_i = (iy+y) * lw + (ix+x);
            if (src_i >= idx_len) continue;
            int ci = indices[src_i];
            if (ci == transparent_idx) { px[dst_i] = 0; continue; }
            px[dst_i] = active_pal[ci];
        }
    }

    kfree(indices);
    out->pixels = px;
    out->width  = lw;
    out->height = lh;
    return 0;
}
