/*
 * gfx.h — OcarinaOs 2D graphics primitives  (Phase 16)
 */
#pragma once
#include <stdint.h>

/* ── Render target ────────────────────────────────────────────────────────
 * By default all gfx_* primitives write to the linear GOP framebuffer.
 * Call gfx_set_target() to redirect output to an off-screen pixel buffer
 * (e.g. a surface_t's pixels array).  Coordinates remain absolute screen
 * coordinates; the driver subtracts the surface origin internally.
 * Call gfx_set_target_fb() to restore framebuffer output.
 *
 * The cursor functions (gfx_cursor_*) always target the framebuffer and
 * are unaffected by the render target setting.
 * ───────────────────────────────────────────────────────────────────────── */
/* Push a new render target.  All subsequent gfx_* calls go to `pixels`.
 * Stack depth is 4 — sufficient for wizard (depth 1) + taskbar (depth 2). */
void gfx_push_target(uint32_t *pixels, int x, int y, int w, int h);

/* Pop the render target stack.  If the stack empties, output returns to the
 * framebuffer.  Safe to call even when the stack is already empty. */
void gfx_pop_target(void);

/* Convenience wrappers for single-level use (no nesting needed) */
static inline void gfx_set_target(uint32_t *p, int x, int y, int w, int h)
{ gfx_push_target(p, x, y, w, h); }
static inline void gfx_set_target_fb(void) { gfx_pop_target(); }

/* ── 2D primitives (framebuffer or active render target) ─────────────────── */
void gfx_put_pixel  (int x, int y, uint32_t color);
void gfx_hline      (int x, int y, int len,  uint32_t color);
void gfx_vline      (int x, int y, int len,  uint32_t color);
void gfx_fill_rect  (int x, int y, int w, int h, uint32_t color);
void gfx_draw_rect  (int x, int y, int w, int h, uint32_t color);

/* ── Rounded rectangles ────────────────────────────────────────────────────
 * r = corner radius in pixels (clamped to min(w,h)/2).
 * gfx_fill_rect_rounded  – solid fill
 * gfx_draw_rect_rounded  – 1-px outline only
 * ───────────────────────────────────────────────────────────────────────── */
void gfx_fill_rect_rounded(int x, int y, int w, int h, int r, uint32_t col);
void gfx_draw_rect_rounded(int x, int y, int w, int h, int r, uint32_t col);

/* ── Vertical gradient fill ─────────────────────────────────────────────── */
void gfx_fill_gradient_v(int x, int y, int w, int h,
                          uint32_t top_col, uint32_t bot_col);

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

/*
 * gfx_set_hw_cursor — notify gfx.c that the VirtIO-GPU hardware cursor is
 * active.  When set, gfx_cursor_move() delegates to virtio_gpu_cursor_move()
 * instead of doing software erase/draw.
 */
void gfx_set_hw_cursor(int active);

/* ── Drop shadow ────────────────────────────────────────────────────────────
 * gfx_drop_shadow — draw a soft drop shadow behind a rectangle.
 * The shadow is offset (+ox, +oy) from (x,y,w,h) and blurred with
 * a simple box blur of radius `r` (1–4 px).
 * `alpha` is the max opacity of the shadow (0–255).
 * Call BEFORE drawing the window/panel on top.
 * ───────────────────────────────────────────────────────────────────────── */
void gfx_drop_shadow(int x, int y, int w, int h,
                     int ox, int oy, int r, uint32_t alpha);