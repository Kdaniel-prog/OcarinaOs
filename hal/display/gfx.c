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
#include <stddef.h>

/* Framebuffer pixel writer. */
static inline void px(int x, int y, uint32_t color) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    if (!base) return;
    if ((uint64_t)x >= fb_get_width() || (uint64_t)y >= fb_get_height()) return;
    ((uint32_t *)(base + (uint64_t)y * pitch))[x] = color;
}

/* ── Public drawing API ──────────────────────────────────────────────────── */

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
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fw) w = fw - x;
    if (y + h > fh) h = fh - y;
    if (w <= 0 || h <= 0) return;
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

/* ── Rounded rectangles (uses isqrt64 / ellipse_xspan above) ────────────── */

void gfx_fill_rect_rounded(int x, int y, int w, int h, int r, uint32_t col) {
    if (w <= 0 || h <= 0) return;
    if (r <= 0) { gfx_fill_rect(x, y, w, h, col); return; }
    int max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;

    /* Centre vertical strip (full width) */
    gfx_fill_rect(x, y + r, w, h - 2 * r, col);
    /* Top / bottom horizontal strips (inner width, no corners) */
    gfx_fill_rect(x + r, y,         w - 2 * r, r, col);
    gfx_fill_rect(x + r, y + h - r, w - 2 * r, r, col);

    /* Four corner quarter-discs (row by row, left half then right half) */
    for (int row = y; row < y + r; row++) {
        int dy = row - (y + r);         /* negative: above centre */
        int xs = ellipse_xspan(r, r, dy);
        gfx_hline(x + r - xs, row, xs, col);          /* TL */
        gfx_hline(x + w - r,  row, xs, col);          /* TR */
    }
    for (int row = y + h - r; row < y + h; row++) {
        int dy = row - (y + h - r);    /* positive: below centre */
        int xs = ellipse_xspan(r, r, dy);
        gfx_hline(x + r - xs, row, xs, col);          /* BL */
        gfx_hline(x + w - r,  row, xs, col);          /* BR */
    }
}

void gfx_draw_rect_rounded(int x, int y, int w, int h, int r, uint32_t col) {
    if (w <= 0 || h <= 0) return;
    if (r <= 0) { gfx_draw_rect(x, y, w, h, col); return; }
    int max_r = (w < h ? w : h) / 2;
    if (r > max_r) r = max_r;

    /* Straight edges (gap at corners) */
    gfx_hline(x + r, y,         w - 2 * r, col);
    gfx_hline(x + r, y + h - 1, w - 2 * r, col);
    gfx_vline(x,         y + r, h - 2 * r, col);
    gfx_vline(x + w - 1, y + r, h - 2 * r, col);

    /* Corner arc pixels (outline only) */
    for (int dy = 0; dy <= r; dy++) {
        int64_t r2 = (int64_t)r * r, dy2 = (int64_t)dy * dy;
        if (dy2 > r2) break;
        int dx = (int)isqrt64(r2 - dy2);
        px(x + r - dx,         y + r - dy,         col); /* TL */
        px(x + w - r - 1 + dx, y + r - dy,         col); /* TR */
        px(x + r - dx,         y + h - r - 1 + dy, col); /* BL */
        px(x + w - r - 1 + dx, y + h - r - 1 + dy, col); /* BR */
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
static int      cur_cx = 0, cur_cy = 0;  /* always the MOUSE position */

/* ── Cursor background: saved FB pixels beneath the cursor sprite ────────── */
/* Saved directly from the framebuffer, not from the backbuf.  This means
 * cursor erase is correct during any boot phase (splash, wizard, desktop)
 * regardless of whether the backbuf has been populated by the compositor.   */
static uint32_t cursor_bg[CUR_H * CUR_W];

static void cursor_save_bg(int x, int y) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    int fw = (int)fb_get_width(), fh = (int)fb_get_height();
    if (!base) return;
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++) {
            int fx = x + c, fy = y + r;
            cursor_bg[r * CUR_W + c] = (fx >= 0 && fx < fw && fy >= 0 && fy < fh)
                ? ((uint32_t *)(base + (uint64_t)fy * pitch))[fx] : 0;
        }
}

static void cursor_restore_bg(int x, int y) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    int fw = (int)fb_get_width(), fh = (int)fb_get_height();
    if (!base) return;
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++) {
            int fx = x + c, fy = y + r;
            if (fx >= 0 && fx < fw && fy >= 0 && fy < fh)
                ((uint32_t *)(base + (uint64_t)fy * pitch))[fx] = cursor_bg[r * CUR_W + c];
        }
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
    cursor_save_bg(cur_cx, cur_cy);
    cursor_draw_shape(cur_cx, cur_cy);
    cur_visible = 1;
}

void gfx_cursor_hide(void) {
    if (!cur_visible) return;
    cursor_restore_bg(cur_cx, cur_cy);
    cur_visible = 0;
}

void gfx_cursor_move(int x, int y) {
    cursor_restore_bg(cur_cx, cur_cy);
    cur_cx = x; cur_cy = y;
    cursor_save_bg(cur_cx, cur_cy);
    cursor_draw_shape(cur_cx, cur_cy);
    cur_visible = 1;
}

void gfx_cursor_show(void) {
    cursor_save_bg(cur_cx, cur_cy);
    cursor_draw_shape(cur_cx, cur_cy);
    cur_visible = 1;
}
