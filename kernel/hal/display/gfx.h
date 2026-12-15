/*
 * gfx.h — OcarinaOs 2D graphics primitives  (Phase 16)
 */
#pragma once
#include <stdint.h>

/* 2D primitives on the linear framebuffer */
void gfx_hline      (int x, int y, int len,  uint32_t color);
void gfx_vline      (int x, int y, int len,  uint32_t color);
void gfx_fill_rect  (int x, int y, int w, int h, uint32_t color);
void gfx_draw_rect  (int x, int y, int w, int h, uint32_t color);

/* Rounded rectangles; r is the corner radius, clamped to min(w,h)/2 */
void gfx_fill_rect_rounded(int x, int y, int w, int h, int r, uint32_t col);
void gfx_draw_rect_rounded(int x, int y, int w, int h, int r, uint32_t col);

/* Software mouse cursor: init draws it, move redraws it, hide erases it, show redraws it in place */
void gfx_cursor_init(int x, int y);
void gfx_cursor_move(int x, int y);
void gfx_cursor_hide(void);
void gfx_cursor_show(void);
