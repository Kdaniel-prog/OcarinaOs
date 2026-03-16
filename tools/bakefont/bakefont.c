/*
 * tools/bakefont/bakefont.c — Pre-bake a TTF font into a kernel C header.
 *
 * Build (host machine, requires libm):
 *   gcc -O2 -o bakefont bakefont.c -lm
 *
 * Usage:
 *   ./bakefont <font.ttf> <size_px> <codepoints_utf8> <out.h>
 *
 *   <codepoints_utf8>  — string of all characters to bake, e.g. " !\"#...~"
 *
 * Output is a self-contained .h with:
 *   - uint8_t ATLAS_PIXELS[ATLAS_H * ATLAS_W]    (greyscale alpha coverage)
 *   - glyph_info_t GLYPHS[N]                     (per-glyph metrics)
 *   - int ATLAS_W, ATLAS_H, GLYPH_COUNT
 *   - lookup table: int glyph_index_for_codepoint(int cp)
 *
 * Uses stb_truetype.h (single-header, public domain).
 * Drop stb_truetype.h into this directory before building.
 *
 * Download stb_truetype.h from:
 *   https://raw.githubusercontent.com/nothings/stb/master/stb_truetype.h
 */

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static uint8_t *read_file(const char *path, long *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "Cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    *out_size = ftell(f);
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)*out_size);
    if (!buf) { fprintf(stderr, "OOM\n"); exit(1); }
    fread(buf, 1, (size_t)*out_size, f);
    fclose(f);
    return buf;
}

/* Decode one UTF-8 codepoint from *s, advance *s past it. */
static int utf8_next(const char **s)
{
    unsigned char c = (unsigned char)**s;
    if (!c) return 0;
    (*s)++;
    if (c < 0x80) return c;
    if ((c & 0xE0) == 0xC0) {
        int r = (c & 0x1F) << 6;
        r |= ((unsigned char)**s & 0x3F); (*s)++;
        return r;
    }
    if ((c & 0xF0) == 0xE0) {
        int r = (c & 0x0F) << 12;
        r |= ((unsigned char)**s & 0x3F) << 6; (*s)++;
        r |= ((unsigned char)**s & 0x3F);      (*s)++;
        return r;
    }
    /* 4-byte */
    int r = (c & 0x07) << 18;
    r |= ((unsigned char)**s & 0x3F) << 12; (*s)++;
    r |= ((unsigned char)**s & 0x3F) << 6;  (*s)++;
    r |= ((unsigned char)**s & 0x3F);       (*s)++;
    return r;
}

/* ── Main ────────────────────────────────────────────────────────────────── */

int main(int argc, char **argv)
{
    if (argc < 5 || argc > 6) {
        fprintf(stderr, "Usage: %s font.ttf size_px codepoints out.h [prefix]\n", argv[0]);
        return 1;
    }
    const char *ttf_path  = argv[1];
    int         px_size   = atoi(argv[2]);
    const char *cp_str    = argv[3];
    const char *out_path  = argv[4];
    const char *prefix    = (argc == 6) ? argv[5] : "font_";

    if (px_size < 4 || px_size > 256) {
        fprintf(stderr, "Size must be 4–256 px.\n"); return 1;
    }

    /* Read font */
    long font_size;
    uint8_t *font_data = read_file(ttf_path, &font_size);

    /* Collect unique codepoints */
    int codepoints[4096]; int ncp = 0;
    const char *p = cp_str;
    for (int cp; (cp = utf8_next(&p)) != 0; ) {
        int dup = 0;
        for (int i = 0; i < ncp; i++) if (codepoints[i] == cp) { dup = 1; break; }
        if (!dup && ncp < 4096) codepoints[ncp++] = cp;
    }
    if (ncp == 0) { fprintf(stderr, "No codepoints.\n"); return 1; }
    fprintf(stderr, "Baking %d glyphs at %d px...\n", ncp, px_size);

    /* Pack atlas — give each glyph a square cell */
    int cell = px_size + 4;               /* glyph + small padding */
    int cols = 16;
    int rows = (ncp + cols - 1) / cols;
    int atlas_w = cols * cell;
    int atlas_h = rows * cell;

    uint8_t *atlas = (uint8_t *)calloc((size_t)atlas_w * (size_t)atlas_h, 1);

    stbtt_fontinfo font;
    stbtt_InitFont(&font, font_data, stbtt_GetFontOffsetForIndex(font_data, 0));
    float scale = stbtt_ScaleForPixelHeight(&font, (float)px_size);

    /* Vertical metrics for line layout */
    int vascent, vdescent, vlinegap;
    stbtt_GetFontVMetrics(&font, &vascent, &vdescent, &vlinegap);
    int px_ascent  = (int)(vascent  * scale + 0.5f);
    int px_descent = (int)(vdescent * scale - 0.5f);  /* negative */
    int px_line_h  = px_ascent - px_descent + (int)(vlinegap * scale + 0.5f);

    typedef struct { int cp, x0, y0, w, h, advance_x, bearing_x, bearing_y; } glyph_t;
    glyph_t *glyphs = (glyph_t *)calloc((size_t)ncp, sizeof(glyph_t));

    for (int i = 0; i < ncp; i++) {
        int col = i % cols, row = i / cols;
        int cell_x = col * cell + 2;
        int cell_y = row * cell + 2;

        int glyph_idx = stbtt_FindGlyphIndex(&font, codepoints[i]);
        int adv, lsb;
        stbtt_GetGlyphHMetrics(&font, glyph_idx, &adv, &lsb);

        int bx0, by0, bx1, by1;
        stbtt_GetGlyphBitmapBox(&font, glyph_idx, scale, scale,
                                &bx0, &by0, &bx1, &by1);
        int bw = bx1 - bx0, bh = by1 - by0;

        if (bw > 0 && bh > 0 && cell_x + bw <= atlas_w && cell_y + bh <= atlas_h) {
            stbtt_MakeGlyphBitmap(&font,
                atlas + cell_y * atlas_w + cell_x, bw, bh, atlas_w,
                scale, scale, glyph_idx);
        }

        glyphs[i].cp        = codepoints[i];
        glyphs[i].x0        = cell_x;
        glyphs[i].y0        = cell_y;
        glyphs[i].w         = bw;
        glyphs[i].h         = bh;
        glyphs[i].advance_x = (int)(adv * scale + 0.5f);
        glyphs[i].bearing_x = (int)(lsb * scale + 0.5f);
        glyphs[i].bearing_y = -by0;
    }

    /* Write header */
    FILE *out = fopen(out_path, "w");
    if (!out) { fprintf(stderr, "Cannot write %s\n", out_path); return 1; }

    /* Build uppercase prefix for #define names */
    char upfx[64]; int ulen=0;
    for (const char *q=prefix; *q && ulen<62; q++)
        upfx[ulen++] = (*q>='a'&&*q<='z') ? *q-32 : *q;
    upfx[ulen]=0;

    fprintf(out, "/* Auto-generated by tools/bakefont/bakefont.c — DO NOT EDIT */\n");
    fprintf(out, "#pragma once\n#include <stdint.h>\n\n");
    fprintf(out, "#define %sATLAS_W     %d\n", upfx, atlas_w);
    fprintf(out, "#define %sATLAS_H     %d\n", upfx, atlas_h);
    fprintf(out, "#define %sGLYPH_COUNT %d\n", upfx, ncp);
    fprintf(out, "#define %sPX_SIZE     %d\n",  upfx, px_size);
    fprintf(out, "#define %sASCENT      %d\n",  upfx, px_ascent);
    fprintf(out, "#define %sDESCENT     %d\n",  upfx, px_descent);
    fprintf(out, "#define %sLINE_H      %d\n\n",upfx, px_line_h);

    /* Atlas pixel data */
    fprintf(out, "static const uint8_t %spixels[%d] = {\n", prefix, atlas_h*atlas_w);
    for (int i = 0; i < atlas_h * atlas_w; i++) {
        if (i % 16 == 0) fprintf(out, "    ");
        fprintf(out, "0x%02X,", atlas[i]);
        if (i % 16 == 15) fprintf(out, "\n");
    }
    fprintf(out, "\n};\n\n");

    /* Glyph table — typedef only in the first header; later ones reuse it */
    fprintf(out, "typedef struct { int cp,x0,y0,w,h,adv,bx,by; } %sglyph_t;\n", prefix);
    fprintf(out, "static const %sglyph_t %sglyphs[%d] = {\n", prefix, prefix, ncp);
    for (int i = 0; i < ncp; i++) {
        fprintf(out, "    {0x%X,%d,%d,%d,%d,%d,%d,%d},\n",
                glyphs[i].cp, glyphs[i].x0, glyphs[i].y0,
                glyphs[i].w,  glyphs[i].h,  glyphs[i].advance_x,
                glyphs[i].bearing_x, glyphs[i].bearing_y);
    }
    fprintf(out, "};\n\n");

    /* Linear-search lookup */
    fprintf(out, "static inline const %sglyph_t *%sfind(int cp) {\n", prefix, prefix);
    fprintf(out, "    for (int i = 0; i < %d; i++)\n", ncp);
    fprintf(out, "        if (%sglyphs[i].cp == cp) return &%sglyphs[i];\n", prefix, prefix);
    fprintf(out, "    return (void*)0;\n}\n");

    fclose(out);
    fprintf(stderr, "Wrote %s  (%dx%d atlas, %d glyphs)\n",
            out_path, atlas_w, atlas_h, ncp);

    free(atlas); free(glyphs); free(font_data);
    return 0;
}
