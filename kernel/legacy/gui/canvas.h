/*
 * canvas.h — OcarinaOs per-window pixel buffer  (Phase 14)
 *
 * Each window gets a canvas_t: an off-screen ARGB pixel buffer.
 * The compositor blits dirty canvases to the framebuffer once per frame.
 *
 * Drawing to a canvas never touches the framebuffer directly — this means:
 *  - No tearing
 *  - Cheap z-order compositing (just blit in z order)
 *  - Widgets draw to canvas; compositor owns the framebuffer
 */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t *pixels;   /* width × height ARGB pixel buffer (kmalloc'd)     */
    int       w, h;     /* canvas dimensions in pixels                       */
    int       dirty;    /* 1 = needs compositing to framebuffer              */
} canvas_t;

/* ── Canvas lifetime ─────────────────────────────────────────────────────── */

/* Allocate a canvas of given size. Returns 0 on success, -1 on OOM. */
int  canvas_create (canvas_t *c, int w, int h);

/* Free the pixel buffer. */
void canvas_destroy(canvas_t *c);

/* ── Drawing primitives (draw to canvas, NOT framebuffer) ────────────────── */

void canvas_clear      (canvas_t *c, uint32_t colour);
void canvas_fill_rect  (canvas_t *c, int x, int y, int w, int h, uint32_t col);
void canvas_draw_rect  (canvas_t *c, int x, int y, int w, int h, uint32_t col);
void canvas_hline      (canvas_t *c, int x, int y, int len, uint32_t col);
void canvas_vline      (canvas_t *c, int x, int y, int len, uint32_t col);
void canvas_put_pixel  (canvas_t *c, int x, int y, uint32_t col);

/* Draw an 8×8 bitmap font character at (x,y) in the canvas. */
void canvas_put_char   (canvas_t *c, int x, int y, char ch,
                        uint32_t fg, uint32_t bg);

/* Draw a null-terminated string. Returns x position after last char. */
int  canvas_put_str    (canvas_t *c, int x, int y, const char *s,
                        uint32_t fg, uint32_t bg);

/* ── Mark dirty ──────────────────────────────────────────────────────────── */
static inline void canvas_mark_dirty(canvas_t *c) { c->dirty = 1; }
static inline void canvas_clear_dirty(canvas_t *c){ c->dirty = 0; }
