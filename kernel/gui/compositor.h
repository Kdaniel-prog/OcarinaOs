/*
 * compositor.h — OcarinaOs Canvas Compositor  (Phase 14)
 *
 * The compositor owns the framebuffer write path.
 * Every frame it blits dirty window canvases in Z order onto the framebuffer.
 *
 * Flow:
 *   1. Desktop event loop calls compositor_tick() once per iteration.
 *   2. compositor_tick() walks the WM z-stack bottom→top.
 *   3. For each window with a dirty canvas it blits the canvas pixels.
 *   4. Finally redraws the software cursor on top.
 *
 * Nothing else should write directly to the framebuffer during normal
 * operation — fb_putc / fb_draw_* are still used by the terminal widget
 * but routed through term_putc which writes to the terminal's canvas.
 */
#pragma once
#include "canvas.h"
#include <stdint.h>

/* ── Compositor init ─────────────────────────────────────────────────────── */
void compositor_init(void);

/* ── Per-frame composite pass ────────────────────────────────────────────── */
/*
 * Call once per event-loop iteration.
 * Blits all dirty canvases to the framebuffer in z-order.
 * Clears dirty flags after blitting.
 * Forces a desktop background repaint if any window moved or closed.
 */
void compositor_tick(void);

/* ── Force full redraw next tick ─────────────────────────────────────────── */
void compositor_invalidate(void);

/* ── Per-window canvas registry ──────────────────────────────────────────── */
/*
 * Associate a canvas with a WM window id.
 * The compositor will blit this canvas at (window->x, window->y) each frame.
 */
int  compositor_register_canvas  (int win_id, canvas_t *canvas);
void compositor_unregister_canvas(int win_id);

/* Get the canvas for a window (NULL if not registered). */
canvas_t *compositor_get_canvas(int win_id);
