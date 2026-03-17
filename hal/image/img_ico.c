/*
 * hal/image/img_ico.c — ICO decoder
 * Picks the largest image in the ICO; delegates to BMP or PNG decoder.
 */
#include "image.h"
#include "../../kernel/mm/heap.h"

#define RL16(p) ((uint16_t)((p)[0]|((p)[1]<<8)))
#define RL32(p) ((uint32_t)((p)[0]|((p)[1]<<8)|((p)[2]<<16)|((p)[3]<<24)))

int img_ico_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (sz < 6) return -1;
    if (RL16(d) != 0 || RL16(d+2) != 1) return -1;
    uint16_t count = RL16(d+4);
    if (count == 0 || sz < 6u + count * 16u) return -1;

    /* Find largest entry */
    uint32_t best_area = 0, best_off = 0, best_sz = 0;
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t *e = d + 6 + i * 16;
        uint32_t ew = e[0] ? e[0] : 256;
        uint32_t eh = e[1] ? e[1] : 256;
        uint32_t area = ew * eh;
        uint32_t off  = RL32(e + 12);
        uint32_t esz  = RL32(e + 8);
        if (area > best_area && off + esz <= sz) {
            best_area = area; best_off = off; best_sz = esz;
        }
    }
    if (best_sz == 0) return -1;

    const uint8_t *img_data = d + best_off;

    /* PNG-embedded ICO */
    if (best_sz >= 8 && img_data[0]==0x89 && img_data[1]=='P')
        return img_png_decode(img_data, best_sz, out);

    /* BMP-embedded: ICO DIB has no file header; prepend a fake BITMAPFILEHEADER */
    if (best_sz < 40) return -1;
    uint8_t *fake = (uint8_t*)kmalloc(best_sz + 14);
    if (!fake) return -1;

    /* BITMAPFILEHEADER */
    fake[0]='B'; fake[1]='M';
    uint32_t total = best_sz + 14;
    fake[2]=(uint8_t)total; fake[3]=(uint8_t)(total>>8);
    fake[4]=(uint8_t)(total>>16); fake[5]=(uint8_t)(total>>24);
    fake[6]=0; fake[7]=0; fake[8]=0; fake[9]=0;
    /* pixel offset = 14 + DIB header size + palette size */
    uint32_t dib_sz  = RL32(img_data);
    uint16_t bpp     = RL16(img_data + 14);
    uint32_t pal_cnt = RL32(img_data + 32);
    if (pal_cnt == 0 && bpp <= 8) pal_cnt = 1u << bpp;
    uint32_t px_off  = 14 + dib_sz + pal_cnt * 4;
    fake[10]=(uint8_t)px_off; fake[11]=(uint8_t)(px_off>>8);
    fake[12]=(uint8_t)(px_off>>16); fake[13]=(uint8_t)(px_off>>24);

    for (uint32_t k = 0; k < best_sz; k++) fake[14+k] = img_data[k];

    /* ICO stores height doubled (XOR + AND mask rows); halve it */
    int32_t *h_field = (int32_t*)(fake + 14 + 8);
    if (*h_field > 0) *h_field /= 2;
    else              *h_field = -(-(*h_field) / 2);

    int ret = img_bmp_decode(fake, (size_t)(best_sz + 14), out);
    kfree(fake);
    return ret;
}
