/*
 * hal/font_atlas.h — Pre-baked TrueType font atlas renderer
 *
 * Phase 18: replaces the 8×8 bitmap font and PSF2 Terminus font with
 * anti-aliased glyphs from a real TrueType font, baked at build time.
 *
 * The kernel never runs stb_truetype — glyph bitmaps are embedded as
 * static uint8_t arrays in include/assets/font_ui16.h etc., generated
 * by tools/bakefont/bakefont.c on the host.
 *
 * USAGE:
 *   font_atlas_init()         — call once after fb_init()
 *   font_atlas_draw_str(x,y,s,fg,bg,size_px)
 *   font_atlas_str_w(s, size_px)    — pixel width of string
 *
 * Alpha blending formula (per channel):
 *   out = (fg * alpha + bg * (255 - alpha)) / 255
 */
#pragma once
#include <stdint.h>

/*
 * font_atlas_init — select and activate the pre-baked atlas for the given
 * pixel size.  Must be called before any draw call.
 * Supported sizes: 16 (body), 32 (headings).  Falls back to 16 if unknown.
 * Returns 0 on success, -1 if the atlas header is not compiled in.
 */
int  font_atlas_init(int size_px);

/*
 * font_atlas_draw_str — draw a UTF-8 string onto the framebuffer at (x,y).
 * fg / bg are 0xRRGGBB colours.  The background is not cleared — pass
 * bg = 0xFF000000 to skip background fill (transparent mode, on canvas).
 * Returns the x position after the last glyph.
 */
int  font_atlas_draw_str(int x, int y, const char *s,
                         uint32_t fg, uint32_t bg, int size_px);

/*
 * font_atlas_str_w — pixel width of string s at the given size.
 */
int  font_atlas_str_w(const char *s, int size_px);

/*
 * font_atlas_glyph_h — pixel height (ascender + descender) at given size.
 */
int  font_atlas_glyph_h(int size_px);
