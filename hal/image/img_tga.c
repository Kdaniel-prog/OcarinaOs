/*
 * hal/image/img_tga.c — TGA decoder
 * Supports: uncompressed (type 2/3) and RLE (type 10/11), 8/16/24/32-bit.
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

int img_tga_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 18) return -1;

    uint8_t  id_len   = d[0];
    uint8_t  cmap_type= d[1];
    uint8_t  img_type = d[2];
    uint16_t width    = (uint16_t)(d[12] | (d[13]<<8));
    uint16_t height   = (uint16_t)(d[14] | (d[15]<<8));
    uint8_t  bpp      = d[16];
    uint8_t  desc     = d[17];

    /* Supported types */
    if (img_type != 2 && img_type != 3 && img_type != 10 && img_type != 11)
        return -1;
    if (bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return -1;
    if (width == 0 || height == 0 || width > 8192 || height > 8192) return -1;

    /* Skip ID and color map */
    uint32_t cmap_entry_size = (d[7] + 7) / 8;
    uint32_t cmap_len        = (uint32_t)(d[5] | (d[6]<<8));
    size_t   data_off        = 18 + id_len + (cmap_type ? cmap_len * cmap_entry_size : 0);
    if (data_off >= sz) return -1;

    int flip_y = !(desc & 0x20); /* bit5=0 → bottom-up */
    int flip_x =  (desc & 0x10); /* bit4=1 → right-to-left */

    uint32_t npx = (uint32_t)width * height;
    uint32_t *px = (uint32_t*)kmalloc(npx * 4);
    if (!px) return -1;

    const uint8_t *src = d + data_off;
    size_t         rem = sz - data_off;
    uint32_t       i   = 0;
    int            rle = (img_type == 10 || img_type == 11);
    uint8_t        Bpp = bpp / 8;

    while (i < npx) {
        if (rle) {
            if (rem < 1) { kfree(px); return -1; }
            uint8_t hdr = *src++; rem--;
            uint32_t cnt = (uint32_t)(hdr & 0x7F) + 1;
            if (hdr & 0x80) {
                /* Run-length packet */
                if (rem < Bpp) { kfree(px); return -1; }
                uint32_t argb;
                if (Bpp == 3)      argb = 0xFF000000u | ((uint32_t)src[2]<<16)|((uint32_t)src[1]<<8)|src[0];
                else if (Bpp == 4) argb = ((uint32_t)src[3]<<24)|((uint32_t)src[2]<<16)|((uint32_t)src[1]<<8)|src[0];
                else if (Bpp == 2) { uint16_t v=(uint16_t)(src[0]|(src[1]<<8)); argb=0xFF000000u|((uint32_t)((v>>10)&0x1F)<<19)|((uint32_t)((v>>5)&0x1F)<<11)|((uint32_t)(v&0x1F)<<3); }
                else               argb = 0xFF000000u | ((uint32_t)src[0]*0x010101u);
                src += Bpp; rem -= Bpp;
                for (uint32_t k = 0; k < cnt && i < npx; k++, i++) px[i] = argb;
            } else {
                /* Raw packet */
                for (uint32_t k = 0; k < cnt && i < npx; k++, i++) {
                    if (rem < Bpp) { kfree(px); return -1; }
                    uint32_t argb;
                    if (Bpp == 3)      argb = 0xFF000000u|((uint32_t)src[2]<<16)|((uint32_t)src[1]<<8)|src[0];
                    else if (Bpp == 4) argb = ((uint32_t)src[3]<<24)|((uint32_t)src[2]<<16)|((uint32_t)src[1]<<8)|src[0];
                    else if (Bpp == 2) { uint16_t v=(uint16_t)(src[0]|(src[1]<<8)); argb=0xFF000000u|((uint32_t)((v>>10)&0x1F)<<19)|((uint32_t)((v>>5)&0x1F)<<11)|((uint32_t)(v&0x1F)<<3); }
                    else               argb = 0xFF000000u | ((uint32_t)src[0]*0x010101u);
                    src += Bpp; rem -= Bpp; px[i] = argb;
                }
            }
        } else {
            if (rem < Bpp) { kfree(px); return -1; }
            uint32_t argb;
            if (Bpp == 3)      argb = 0xFF000000u|((uint32_t)src[2]<<16)|((uint32_t)src[1]<<8)|src[0];
            else if (Bpp == 4) argb = ((uint32_t)src[3]<<24)|((uint32_t)src[2]<<16)|((uint32_t)src[1]<<8)|src[0];
            else if (Bpp == 2) { uint16_t v=(uint16_t)(src[0]|(src[1]<<8)); argb=0xFF000000u|((uint32_t)((v>>10)&0x1F)<<19)|((uint32_t)((v>>5)&0x1F)<<11)|((uint32_t)(v&0x1F)<<3); }
            else               argb = 0xFF000000u | ((uint32_t)src[0]*0x010101u);
            src += Bpp; rem -= Bpp; px[i++] = argb;
        }
    }

    /* Flip vertically if bottom-up */
    if (flip_y) {
        for (uint16_t row = 0; row < height / 2; row++) {
            uint32_t *a = px + row * width;
            uint32_t *b = px + (height - 1 - row) * width;
            for (uint16_t c = 0; c < width; c++) { uint32_t t=a[c]; a[c]=b[c]; b[c]=t; }
        }
    }
    if (flip_x) {
        for (uint16_t row = 0; row < height; row++) {
            uint32_t *r = px + row * width;
            for (uint16_t l = 0, ri = width-1; l < ri; l++, ri--) { uint32_t t=r[l]; r[l]=r[ri]; r[ri]=t; }
        }
    }

    out->pixels = px;
    out->width  = width;
    out->height = height;
    return 0;
}
