#pragma once
/*
 * hal/psf.h — OcarinaOs PSF2 (PC Screen Font v2) renderer
 *
 * Replaces the raw 8×8 bitmap hack in setup_wizard.c / taskbar.c.
 * Provides clean, anti-alias-ready glyph rendering at any scale.
 *
 * Usage:
 *   psf_init()              — call once after fb_init()
 *   psf_putchar(x,y,c,fg,bg,sc)
 *   psf_puts(x,y,s,fg,bg,sc)
 *   psf_puts_c(cx,y,s,fg,bg,sc)   — horizontally centred
 *   psf_str_w(s,sc)               — pixel width of string at scale sc
 *
 * The font is embedded in font_data.h as a raw PSF2 byte array.
 * Default glyph size: 8 wide × 16 tall (Terminus 8×16 subset).
 *
 * Scaling:
 *   sc=1 → 8×16 px  (body text, labels)
 *   sc=2 → 16×32 px (headings, titles)
 *   sc=3 → 24×48 px (hero text)
 *
 * Smoothing: at sc≥2 each logical pixel is rendered as a filled
 * rectangle, giving a clean blocky look that suits pixel-art UIs.
 * For true sub-pixel smoothing a full FreeType port is needed —
 * this is the best achievable without floating-point or heap.
 */

#include <stdint.h>

/* Glyph dimensions of the embedded font */
#define PSF_GW   8    /* glyph width  in pixels */
#define PSF_GH  16    /* glyph height in pixels */

/*
 * psf_init — must be called once after fb_init().
 * Parses the embedded font_data[] array and sets up internal pointers.
 * Returns 0 on success, -1 if the font magic is wrong.
 */
int  psf_init(void);

/*
 * psf_putchar — render a single character at (x,y).
 *   fg, bg : 0xRRGGBB colours
 *   sc     : scale factor (1, 2, 3 …)
 */
void psf_putchar(int x, int y, char c, uint32_t fg, uint32_t bg, int sc);

/*
 * psf_puts — render a NUL-terminated string left-aligned at (x,y).
 */
void psf_puts(int x, int y, const char *s, uint32_t fg, uint32_t bg, int sc);

/*
 * psf_puts_c — render string horizontally centred around cx.
 */
void psf_puts_c(int cx, int y, const char *s, uint32_t fg, uint32_t bg, int sc);

/*
 * psf_str_w — pixel width of string s at scale sc (excluding trailing gap).
 */
int  psf_str_w(const char *s, int sc);

/*
 * psf_glyph_h — pixel height of a glyph at scale sc.
 */
static inline int psf_glyph_h(int sc){ return PSF_GH * sc; }

/*
 * psf_glyph_w — pixel width of one glyph at scale sc (includes 1-px gap).
 */
static inline int psf_glyph_w(int sc){ return PSF_GW * sc + sc; }
