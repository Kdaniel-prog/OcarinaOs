/*
 * hal/psf.c — OcarinaOs PSF2 font renderer
 *
 * Works with any PSF2 font embedded as font_data[] in font_data.h.
 * The recommended font is Terminus Bold 8×16 (ter-b16.psf).
 *
 * To embed a different PSF2 font:
 *   xxd -i ter-b16.psf | sed 's/unsigned/static const unsigned/' > font_data.h
 *   Rename the array and length to  font_data[]  and  font_data_len.
 *
 * Rendering model
 * ───────────────
 *   Each PSF2 glyph is stored as PSF_GH rows of ceil(PSF_GW/8) bytes.
 *   For our 8-wide font: 1 byte per row, MSB = leftmost pixel.
 *   At scale sc, each pixel becomes an sc×sc filled rectangle.
 *   Background fill covers the full glyph cell including the 1-px gap
 *   column — so glyphs tile cleanly with no ghosting.
 */

#include "psf.h"
#include "font_data.h"      /* font_data[], font_data_len              */
#include "fb.h"             /* fb_get_base/pitch/width/height          */
#include <stdint.h>

/* ── PSF2 file header ── */
typedef struct {
    uint32_t magic;       /* 0x864AB572                                */
    uint32_t version;     /* 0                                         */
    uint32_t hdrsize;     /* offset of bitmaps in file                 */
    uint32_t flags;       /* 0 = no unicode table, 1 = has table       */
    uint32_t numglyph;    /* number of glyphs                          */
    uint32_t bytesperglyph;
    uint32_t height;      /* glyph height in pixels                    */
    uint32_t width;       /* glyph width in pixels                     */
} psf2_hdr_t;

#define PSF2_MAGIC 0x864AB572u

/* ── Internal state ── */
static const uint8_t *g_glyphs    = (void*)0;  /* pointer to bitmap data  */
static uint32_t       g_bpg       = PSF_GH;    /* bytes per glyph         */
static uint32_t       g_numglyph  = 256;

/* ── Framebuffer access ── */
static inline void fb_px(int x, int y, uint32_t c){
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    uint64_t  sw    = fb_get_width();
    uint64_t  sh    = fb_get_height();
    if((uint64_t)x >= sw || (uint64_t)y >= sh) return;
    ((uint32_t*)(base + (uint64_t)y * pitch))[x] = c;
}

static void fb_fillrect(int x, int y, int w, int h, uint32_t c){
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    uint64_t  sw    = fb_get_width();
    uint64_t  sh    = fb_get_height();
    for(int row = 0; row < h; row++){
        int fy = y + row;
        if((uint64_t)fy >= sh) break;
        uint32_t *line = (uint32_t*)(base + (uint64_t)fy * pitch);
        for(int col = 0; col < w; col++){
            int fx = x + col;
            if((uint64_t)fx < sw) line[fx] = c;
        }
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * psf_init
 * ════════════════════════════════════════════════════════════════════════════ */
int psf_init(void){
    if(font_data_len < (int)sizeof(psf2_hdr_t)) return -1;
    const psf2_hdr_t *hdr = (const psf2_hdr_t*)font_data;
    if(hdr->magic != PSF2_MAGIC) return -1;

    g_bpg      = hdr->bytesperglyph;
    g_numglyph = hdr->numglyph;
    g_glyphs   = font_data + hdr->hdrsize;
    return 0;
}

/* ════════════════════════════════════════════════════════════════════════════
 * psf_putchar
 * ════════════════════════════════════════════════════════════════════════════ */
void psf_putchar(int x, int y, char c, uint32_t fg, uint32_t bg, int sc){
    if(!g_glyphs) return;

    unsigned int idx = (unsigned char)c;
    if(idx >= g_numglyph) idx = '?';

    const uint8_t *glyph = g_glyphs + idx * g_bpg;
    int bytes_per_row = (PSF_GW + 7) / 8;   /* = 1 for 8-wide font      */

    /* Fill full cell background (including inter-glyph gap column) */
    int cell_w = PSF_GW * sc + sc;
    int cell_h = PSF_GH * sc;
    fb_fillrect(x, y, cell_w, cell_h, bg);

    /* Render each pixel.
     * font_data.h uses LSB-first: leftmost pixel = bit 0 of each byte.
     * bit_pos = bit%8 reads bit0 → leftmost, bit7 → rightmost. */
    for(int row = 0; row < PSF_GH; row++){
        for(int bit = 0; bit < PSF_GW; bit++){
            int byte_idx = bit / 8;
            int bit_pos  = bit % 8;
            int on = (glyph[row * bytes_per_row + byte_idx] >> bit_pos) & 1;
            if(on){
                fb_fillrect(x + bit * sc, y + row * sc, sc, sc, fg);
            }
        }
    }
}

/* ════════════════════════════════════════════════════════════════════════════
 * psf_puts
 * ════════════════════════════════════════════════════════════════════════════ */
void psf_puts(int x, int y, const char *s, uint32_t fg, uint32_t bg, int sc){
    int gw = PSF_GW * sc + sc;   /* advance per glyph */
    for(; *s; s++, x += gw)
        psf_putchar(x, y, *s, fg, bg, sc);
}

/* ════════════════════════════════════════════════════════════════════════════
 * psf_str_w
 * ════════════════════════════════════════════════════════════════════════════ */
int psf_str_w(const char *s, int sc){
    int n = 0;
    while(*s++){n++;}
    if(n == 0) return 0;
    /* n glyphs, each (PSF_GW*sc + sc) wide, minus trailing gap */
    return n * (PSF_GW * sc + sc) - sc;
}

/* ════════════════════════════════════════════════════════════════════════════
 * psf_puts_c
 * ════════════════════════════════════════════════════════════════════════════ */
void psf_puts_c(int cx, int y, const char *s, uint32_t fg, uint32_t bg, int sc){
    int w = psf_str_w(s, sc);
    psf_puts(cx - w/2, y, s, fg, bg, sc);
}