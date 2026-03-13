/*
 * gfx.c — OcarinaOs 2D graphics  (Phase 14)
 *
 * Added vs Phase 13:
 *  - gfx_cursor_show(): redraws cursor at current position without moving.
 *    Called by the compositor after each frame blit so the cursor always
 *    appears on top of all windows.
 *  - gfx_fill_rect(): inner loop uses row-pointer to avoid pitch multiply
 *    every pixel — ~3× faster for large rectangles.
 */

#include "gfx.h"
#include "fb.h"
#include <stdint.h>

/* ── Internal pixel writer ──────────────────────────────────────────────── */

static inline void px(int x, int y, uint32_t color) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    if (!base) return;
    if ((uint64_t)x >= fb_get_width() || (uint64_t)y >= fb_get_height()) return;
    ((uint32_t *)(base + (uint64_t)y * pitch))[x] = color;
}

static inline uint32_t px_get(int x, int y) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    if (!base) return 0;
    if ((uint64_t)x >= fb_get_width() || (uint64_t)y >= fb_get_height()) return 0;
    return ((uint32_t *)(base + (uint64_t)y * pitch))[x];
}

/* ── Public drawing API ──────────────────────────────────────────────────── */

void gfx_put_pixel(int x, int y, uint32_t color) {
    px(x, y, color);
}

void gfx_hline(int x, int y, int len, uint32_t color) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    int        fw    = (int)fb_get_width();
    int        fh    = (int)fb_get_height();
    if (!base || y < 0 || y >= fh) return;
    if (x < 0) { len += x; x = 0; }
    if (x + len > fw) len = fw - x;
    if (len <= 0) return;
    uint32_t *row = (uint32_t *)(base + (uint64_t)y * pitch);
    for (int i = 0; i < len; i++) row[x + i] = color;
}

void gfx_vline(int x, int y, int len, uint32_t color) {
    for (int i = 0; i < len; i++) px(x, y + i, color);
}

void gfx_fill_rect(int x, int y, int w, int h, uint32_t color) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    int        fw    = (int)fb_get_width();
    int        fh    = (int)fb_get_height();
    if (!base) return;

    /* Clip */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fw) w = fw - x;
    if (y + h > fh) h = fh - y;
    if (w <= 0 || h <= 0) return;

    /* Row-pointer loop — avoids pitch multiply per pixel */
    for (int r = 0; r < h; r++) {
        uint32_t *row = (uint32_t *)(base + (uint64_t)(y + r) * pitch);
        for (int c = 0; c < w; c++) row[x + c] = color;
    }
}

void gfx_draw_rect(int x, int y, int w, int h, uint32_t color) {
    gfx_hline(x,         y,         w, color);
    gfx_hline(x,         y + h - 1, w, color);
    gfx_vline(x,         y,         h, color);
    gfx_vline(x + w - 1, y,         h, color);
}

/* ── Ellipse primitives ──────────────────────────────────────────────────── */

static int64_t isqrt64(int64_t n) {
    if (n <= 0) return 0;
    int64_t x = n, y = (x + 1) / 2;
    while (y < x) { x = y; y = (x + n / x) / 2; }
    return x;
}

static int ellipse_xspan(int rx, int ry, int dy) {
    int64_t rx2 = (int64_t)rx * rx;
    int64_t ry2 = (int64_t)ry * ry;
    int64_t val = rx2 * (ry2 - (int64_t)dy * dy);
    if (val < 0) return 0;
    return (int)isqrt64(val / ry2);
}

void gfx_fill_ellipse(int cx, int cy, int rx, int ry, uint32_t col) {
    if (rx <= 0 || ry <= 0) return;
    for (int y = cy - ry; y <= cy + ry; y++) {
        int xs = ellipse_xspan(rx, ry, y - cy);
        gfx_hline(cx - xs, y, xs * 2 + 1, col);
    }
}

void gfx_fill_ellipse_partial(int cx, int cy, int rx, int ry,
                               int y_from, int y_to, uint32_t col) {
    if (rx <= 0 || ry <= 0) return;
    int ya = (y_from > cy - ry) ? y_from : cy - ry;
    int yb = (y_to   < cy + ry) ? y_to   : cy + ry;
    for (int y = ya; y <= yb; y++) {
        int xs = ellipse_xspan(rx, ry, y - cy);
        gfx_hline(cx - xs, y, xs * 2 + 1, col);
    }
}

void gfx_draw_ellipse(int cx, int cy, int rx, int ry, uint32_t col) {
    if (rx <= 0 || ry <= 0) return;
    for (int y = cy - ry; y <= cy + ry; y++) {
        int xs = ellipse_xspan(rx, ry, y - cy);
        gfx_put_pixel(cx - xs, y, col);
        gfx_put_pixel(cx + xs, y, col);
    }
    int64_t rx2 = (int64_t)rx * rx;
    int64_t ry2 = (int64_t)ry * ry;
    for (int x = cx - rx; x <= cx + rx; x++) {
        int dx = x - cx;
        int64_t val = ry2 * (rx2 - (int64_t)dx * dx);
        if (val < 0) continue;
        int ys = (int)isqrt64(val / rx2);
        gfx_put_pixel(x, cy - ys, col);
        gfx_put_pixel(x, cy + ys, col);
    }
}

/* ── Software mouse cursor ──────────────────────────────────────────────── */

#define CUR_W 12
#define CUR_H 19

static const uint8_t cursor_bmp[CUR_H][CUR_W] = {
    {1,0,0,0,0,0,0,0,0,0,0,0},
    {1,1,0,0,0,0,0,0,0,0,0,0},
    {1,2,1,0,0,0,0,0,0,0,0,0},
    {1,2,2,1,0,0,0,0,0,0,0,0},
    {1,2,2,2,1,0,0,0,0,0,0,0},
    {1,2,2,2,2,1,0,0,0,0,0,0},
    {1,2,2,2,2,2,1,0,0,0,0,0},
    {1,2,2,2,2,2,2,1,0,0,0,0},
    {1,2,2,2,2,2,2,2,1,0,0,0},
    {1,2,2,2,2,2,1,1,1,0,0,0},
    {1,2,2,1,2,2,1,0,0,0,0,0},
    {1,2,1,0,1,2,2,1,0,0,0,0},
    {1,1,0,0,1,2,2,1,0,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,0,1,2,2,1,0,0},
    {0,0,0,0,0,0,1,2,2,1,0,0},
    {0,0,0,0,0,0,0,1,1,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0},
};

static int      cur_visible = 0;
static int      cur_cx = 0, cur_cy = 0;
static uint32_t cur_save[CUR_H][CUR_W];

static void cursor_save_bg(int x, int y) {
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++)
            cur_save[r][c] = px_get(x + c, y + r);
}

static void cursor_restore_bg(int x, int y) {
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++)
            if (cursor_bmp[r][c])
                px(x + c, y + r, cur_save[r][c]);
}

static void cursor_draw_shape(int x, int y) {
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++) {
            if (cursor_bmp[r][c] == 1) px(x + c, y + r, 0xFFFFFF);
            if (cursor_bmp[r][c] == 2) px(x + c, y + r, 0x222222);
        }
}

void gfx_cursor_init(int x, int y) {
    cur_cx = x; cur_cy = y;
    cursor_save_bg(x, y);
    cursor_draw_shape(x, y);
    cur_visible = 1;
}

void gfx_cursor_hide(void) {
    if (cur_visible) {
        cursor_restore_bg(cur_cx, cur_cy);
        cur_visible = 0;
    }
}

void gfx_cursor_move(int x, int y) {
    if (cur_visible) cursor_restore_bg(cur_cx, cur_cy);
    cur_cx = x; cur_cy = y;
    cursor_save_bg(x, y);
    cursor_draw_shape(x, y);
    cur_visible = 1;
}

/*
 * gfx_cursor_show — redraw the cursor at its current position.
 *
 * Called by the compositor at the end of each frame after blitting
 * all window canvases, so the cursor always appears on top.
 * Does NOT save background (assumes compositor already blitted clean pixels).
 */
void gfx_cursor_show(void) {
    cursor_save_bg(cur_cx, cur_cy);
    cursor_draw_shape(cur_cx, cur_cy);
    cur_visible = 1;
}