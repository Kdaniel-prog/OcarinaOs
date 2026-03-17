/*
 * hal/image/image.c — Magic-byte dispatcher
 */
#include "image.h"

int image_decode(const uint8_t *d, size_t sz, image_t *out) {
    if (!d || sz < 4 || !out) return -1;

    /* PNG: \x89PNG */
    if (sz >= 8 && d[0]==0x89 && d[1]=='P' && d[2]=='N' && d[3]=='G')
        return img_png_decode(d, sz, out);

    /* JPEG: \xFF\xD8\xFF */
    if (sz >= 3 && d[0]==0xFF && d[1]==0xD8 && d[2]==0xFF)
        return img_jpg_decode(d, sz, out);

    /* GIF: GIF87a / GIF89a */
    if (sz >= 6 && d[0]=='G' && d[1]=='I' && d[2]=='F')
        return img_gif_decode(d, sz, out);

    /* BMP: BM */
    if (sz >= 2 && d[0]=='B' && d[1]=='M')
        return img_bmp_decode(d, sz, out);

    /* QOI: qoif */
    if (sz >= 4 && d[0]=='q' && d[1]=='o' && d[2]=='i' && d[3]=='f')
        return img_qoi_decode(d, sz, out);

    /* ICO: \x00\x00\x01\x00 */
    if (sz >= 4 && d[0]==0 && d[1]==0 && d[2]==1 && d[3]==0)
        return img_ico_decode(d, sz, out);

    /* PPM/PGM/PBM: P1–P6 */
    if (sz >= 2 && d[0]=='P' && d[1]>='1' && d[1]<='6')
        return img_ppm_decode(d, sz, out);

    /* SVG: text starts with '<' or whitespace + '<' */
    if (sz >= 5) {
        size_t i = 0;
        while (i < sz && (d[i]==' '||d[i]=='\t'||d[i]=='\n'||d[i]=='\r')) i++;
        if (i < sz && d[i] == '<') return img_svg_decode(d, sz, out);
    }

    /* TGA: no magic — try last */
    return img_tga_decode(d, sz, out);
}
