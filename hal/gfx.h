/*
 * gfx.h — OcarinaOs 2D graphics primitives  (Phase 14)
 */
#pragma once
#include <stdint.h>

/* ── 2D primitives (direct framebuffer) ──────────────────────────────────── */
void gfx_put_pixel  (int x, int y, uint32_t color);
void gfx_hline      (int x, int y, int len,  uint32_t color);
void gfx_vline      (int x, int y, int len,  uint32_t color);
void gfx_fill_rect  (int x, int y, int w, int h, uint32_t color);
void gfx_draw_rect  (int x, int y, int w, int h, uint32_t color);

void gfx_fill_ellipse        (int cx, int cy, int rx, int ry, uint32_t col);
void gfx_draw_ellipse        (int cx, int cy, int rx, int ry, uint32_t col);
void gfx_fill_ellipse_partial(int cx, int cy, int rx, int ry,
                               int y_from, int y_to, uint32_t col);

/* ── Software mouse cursor ────────────────────────────────────────────────
 * gfx_cursor_init  – draw cursor at (x,y) for the first time
 * gfx_cursor_move  – erase old, save bg, redraw at new position
 * gfx_cursor_hide  – erase and restore background
 * gfx_cursor_show  – redraw cursor at current position (after compositing)
 * ───────────────────────────────────────────────────────────────────────── */
void gfx_cursor_init(int x, int y);
void gfx_cursor_move(int x, int y);
void gfx_cursor_hide(void);
void gfx_cursor_show(void);   /* NEW: redraw at current pos without moving */