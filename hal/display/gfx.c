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
#include "virtio_gpu.h"
#include <stdint.h>
#include <stddef.h>

/* ── Render target stack ─────────────────────────────────────────────────── */

#define RT_MAX 4
typedef struct { uint32_t *p; int x, y, w, h; } rt_entry_t;
static rt_entry_t g_rt_stack[RT_MAX];
static int        g_rt_top = -1;   /* -1 = stack empty → use framebuffer */

/* Per-level dirty flags: set when any pixel is written to that RT level.
 * gfx_rt_take_dirty() reads and clears the flag for the CURRENT level,
 * letting callers (e.g. wz_pause) detect whether their surface changed
 * without being confused by draws to a child RT (e.g. taskbar on top). */
static int g_rt_dirty[RT_MAX];   /* one flag per stack slot */

/* Active render target shortcuts (updated on every push/pop) */
static uint32_t *g_rt   = NULL;
static int       g_rt_x = 0, g_rt_y = 0, g_rt_w = 0, g_rt_h = 0;

static void rt_sync(void) {
    if (g_rt_top >= 0) {
        rt_entry_t *e = &g_rt_stack[g_rt_top];
        g_rt = e->p; g_rt_x = e->x; g_rt_y = e->y;
        g_rt_w = e->w; g_rt_h = e->h;
    } else {
        g_rt = NULL;
    }
}

void gfx_push_target(uint32_t *pixels, int x, int y, int w, int h)
{
    if (g_rt_top < RT_MAX - 1) {
        g_rt_top++;
        g_rt_stack[g_rt_top] = (rt_entry_t){ pixels, x, y, w, h };
    }
    rt_sync();
}

void gfx_pop_target(void)
{
    if (g_rt_top >= 0) g_rt_top--;
    rt_sync();
}

/* ── Render target accessors ────────────────────────────────────────────── */

uint32_t *gfx_rt_pixels(void) {
    if (g_rt) return g_rt;
    return (uint32_t *)fb_get_base();
}
int gfx_rt_stride(void) {
    if (g_rt) return g_rt_w;
    return (int)fb_get_width();
}
int gfx_rt_ox(void) { return g_rt ? g_rt_x : 0; }
int gfx_rt_oy(void) { return g_rt ? g_rt_y : 0; }
int gfx_rt_w(void)  { return g_rt ? g_rt_w : (int)fb_get_width();  }
int gfx_rt_h(void)  { return g_rt ? g_rt_h : (int)fb_get_height(); }

/* gfx_rt_take_dirty — returns 1 if the CURRENT RT stack level was written to
 * since the last call, then clears the flag.  Call from wz_pause() to check
 * whether the wizard surface changed without being confused by child-level
 * draws (e.g. taskbar at g_rt_top+1 does NOT pollute level g_rt_top). */
int gfx_rt_take_dirty(void)
{
    if (g_rt_top < 0) return 0;
    int d = g_rt_dirty[g_rt_top];
    g_rt_dirty[g_rt_top] = 0;
    return d;
}

/* ── Internal pixel writers ──────────────────────────────────────────────── */

/* px — write to active render target (surface or framebuffer).
 * When writing to a surface (render target), force alpha=0xFF so that solid
 * draw operations are opaque regardless of whether callers include an alpha
 * byte in the color constant.  The framebuffer path is unchanged. */
static inline void px(int x, int y, uint32_t color) {
    if (g_rt) {
        int lx = x - g_rt_x, ly = y - g_rt_y;
        if (lx < 0 || ly < 0 || lx >= g_rt_w || ly >= g_rt_h) return;
        g_rt[ly * g_rt_w + lx] = color | 0xFF000000u;
        if (g_rt_top >= 0) g_rt_dirty[g_rt_top] = 1;
        return;
    }
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    if (!base) return;
    if ((uint64_t)x >= fb_get_width() || (uint64_t)y >= fb_get_height()) return;
    ((uint32_t *)(base + (uint64_t)y * pitch))[x] = color;
}

/* px_fb — always write to framebuffer (used by cursor code) */
static inline void px_fb(int x, int y, uint32_t color) {
    uint8_t  *base  = fb_get_base();
    uint64_t  pitch = fb_get_pitch();
    if (!base) return;
    if ((uint64_t)x >= fb_get_width() || (uint64_t)y >= fb_get_height()) return;
    ((uint32_t *)(base + (uint64_t)y * pitch))[x] = color;
}

/* px_get — always read from framebuffer (cursor background save) */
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
    if (g_rt) {
        int ly = y - g_rt_y;
        if (ly < 0 || ly >= g_rt_h) return;
        int lx = x - g_rt_x;
        if (lx < 0) { len += lx; lx = 0; }
        if (lx + len > g_rt_w) len = g_rt_w - lx;
        if (len <= 0) return;
        uint32_t *row = g_rt + ly * g_rt_w + lx;
        uint32_t c = color | 0xFF000000u;
        for (int i = 0; i < len; i++) row[i] = c;
        if (g_rt_top >= 0) g_rt_dirty[g_rt_top] = 1;
        return;
    }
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
    if (g_rt) {
        int lx = x - g_rt_x, ly = y - g_rt_y;
        if (lx < 0) { w += lx; lx = 0; }
        if (ly < 0) { h += ly; ly = 0; }
        if (lx + w > g_rt_w) w = g_rt_w - lx;
        if (ly + h > g_rt_h) h = g_rt_h - ly;
        if (w <= 0 || h <= 0) return;
        uint32_t c = color | 0xFF000000u;
        for (int r = 0; r < h; r++) {
            uint32_t *row = g_rt + (ly + r) * g_rt_w + lx;
            for (int col = 0; col < w; col++) row[col] = c;
        }
        if (g_rt_top >= 0) g_rt_dirty[g_rt_top] = 1;
        return;
    }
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

/* ── Vertical gradient ───────────────────────────────────────────────────── */

void gfx_fill_gradient_v(int x, int y, int w, int h,
                          uint32_t top_col, uint32_t bot_col) {
    if (h <= 0 || w <= 0) return;
    int tr = (int)((top_col >> 16) & 0xFF), tg = (int)((top_col >> 8) & 0xFF),
        tb = (int)(top_col & 0xFF);
    int br = (int)((bot_col >> 16) & 0xFF), bg = (int)((bot_col >> 8) & 0xFF),
        bb = (int)(bot_col & 0xFF);
    for (int i = 0; i < h; i++) {
        int rv = tr + (br - tr) * i / h;
        int gv = tg + (bg - tg) * i / h;
        int bv = tb + (bb - tb) * i / h;
        uint32_t c = ((uint32_t)rv << 16) | ((uint32_t)gv << 8) | (uint32_t)bv;
        gfx_hline(x, y + i, w, c);
    }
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
        gfx_put_pixel(x + r - dx,         y + r - dy,         col); /* TL */
        gfx_put_pixel(x + w - r - 1 + dx, y + r - dy,         col); /* TR */
        gfx_put_pixel(x + r - dx,         y + h - r - 1 + dy, col); /* BL */
        gfx_put_pixel(x + w - r - 1 + dx, y + h - r - 1 + dy, col); /* BR */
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

/* I-beam (text) cursor — centered design, hotspot at (5,9).
 * stem = cols 4(white),5(dark),6(white)
 * serifs = cols 1–9 at rows 0–1 and rows 17–18. */
static const uint8_t cursor_bmp_text[CUR_H][CUR_W] = {
    {0,1,2,2,2,2,2,2,2,1,0,0},  /*  0 top serif      */
    {0,1,1,1,2,2,2,1,1,1,0,0},  /*  1 serif fill      */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  2 stem            */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  3                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  4                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  5                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  6                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  7                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  8                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /*  9 ← hotspot row   */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /* 10                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /* 11                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /* 12                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /* 13                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /* 14                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /* 15                 */
    {0,0,0,0,1,2,1,0,0,0,0,0},  /* 16                 */
    {0,1,1,1,2,2,2,1,1,1,0,0},  /* 17 serif fill      */
    {0,1,2,2,2,2,2,2,2,1,0,0},  /* 18 bottom serif    */
};
/* Hotspot for each shape: (off_x, off_y) = point within the bitmap that
 * corresponds to the actual mouse click position.
 * Arrow: (0,0) — top-left.
 * I-beam: (5,9) — center of stem. */
static int      g_cursor_shape  = 0;  /* 0=arrow 1=text(I-beam) */
static int      g_cur_off_x     = 0;  /* bitmap = mouse - offset */
static int      g_cur_off_y     = 0;
static int      cur_visible = 0;
static int      cur_cx = 0, cur_cy = 0;  /* always the MOUSE position */
static int      g_hw_cursor_init = 0;

/* ── Backbuffer registration (API kept for compositor_init) ──────────────── */
/* Cursor erase now uses direct FB save/restore (cursor_bg array) so it
 * works in every phase, including splash and setup wizard where the backbuf
 * does not yet have valid content.                                           */
static uint32_t *g_backbuf_ptr = NULL;
static int       g_backbuf_sw  = 0;

void gfx_set_backbuf(uint32_t *buf, int sw) { g_backbuf_ptr = buf; g_backbuf_sw = sw; }
void gfx_set_hw_cursor(int active)           { g_hw_cursor_init = active; }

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
    const uint8_t (*bmp)[CUR_W] = (g_cursor_shape == 1) ? cursor_bmp_text : cursor_bmp;
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++) {
            if (bmp[r][c] == 1) px_fb(x + c, y + r, 0xFFFFFF);
            if (bmp[r][c] == 2) px_fb(x + c, y + r, 0x222222);
        }
}

/* Helper: bitmap top-left given current mouse pos + active offset */
static inline int cur_bx(void) { return cur_cx - g_cur_off_x; }
static inline int cur_by(void) { return cur_cy - g_cur_off_y; }

void gfx_cursor_set_shape(int shape) {
    if (shape == g_cursor_shape) return;
    /* Restore bg at old bitmap position */
    if (cur_visible) cursor_restore_bg(cur_bx(), cur_by());
    g_cursor_shape = shape;
    g_cur_off_x    = (shape == GFX_CURSOR_TEXT) ? 5 : 0;
    g_cur_off_y    = (shape == GFX_CURSOR_TEXT) ? 9 : 0;
    if (!cur_visible) return;
    /* Save + draw at new bitmap position */
    cursor_save_bg(cur_bx(), cur_by());
    cursor_draw_shape(cur_bx(), cur_by());
}

void gfx_cursor_init(int x, int y) {
    cur_cx = x; cur_cy = y;
    cursor_save_bg(cur_bx(), cur_by());
    cursor_draw_shape(cur_bx(), cur_by());
    cur_visible = 1;
}

void gfx_cursor_hide(void) {
    if (g_hw_cursor_init) return;
    if (!cur_visible) return;
    cursor_restore_bg(cur_bx(), cur_by());
    cur_visible = 0;
}

void gfx_cursor_move(int x, int y) {
    if (virtio_gpu_active() && g_hw_cursor_init) {
        cur_cx = x; cur_cy = y;
        virtio_gpu_cursor_move(x, y);
        return;
    }
    cursor_restore_bg(cur_bx(), cur_by());
    cur_cx = x; cur_cy = y;
    cursor_save_bg(cur_bx(), cur_by());
    cursor_draw_shape(cur_bx(), cur_by());
    cur_visible = 1;
}

/* ── Drop shadow ──────────────────────────────────────────────────────────── */

/*
 * gfx_drop_shadow — draw a soft drop shadow behind a rectangle.
 *
 * Shadow rect spans (x+ox-r .. x+ox+w+r, y+oy-r .. y+oy+h+r).
 * Pixels inside the core rect get full `alpha`; pixels in the
 * outer margin of width `r` are attenuated linearly.
 * The shadow colour is 0x000000 (black).  Alpha-blended onto the
 * current render target (or framebuffer).
 */
void gfx_drop_shadow(int x, int y, int w, int h,
                     int ox, int oy, int r, uint32_t alpha)
{
    if (r < 1) r = 1;
    if (r > 4) r = 4;
    if (alpha == 0 || w <= 0 || h <= 0) return;

    /* Shadow rectangle corners */
    int sx0 = x + ox - r;
    int sy0 = y + oy - r;
    int sx1 = x + ox + w + r;
    int sy1 = y + oy + h + r;

    /* Core rectangle (full alpha) */
    int cx0 = x + ox;
    int cy0 = y + oy;
    int cx1 = x + ox + w;
    int cy1 = y + oy + h;

    for (int py = sy0; py < sy1; py++) {
        for (int px2 = sx0; px2 < sx1; px2++) {
            /* Distance from the core rect edge (0 inside, >0 in margin) */
            int dist = 0;
            int dl = cx0 - px2;   if (dl > 0 && dl > dist) dist = dl;
            int dr = px2 - cx1 + 1; if (dr > 0 && dr > dist) dist = dr;
            int dt = cy0 - py;    if (dt > 0 && dt > dist) dist = dt;
            int db = py - cy1 + 1;  if (db > 0 && db > dist) dist = db;

            uint32_t a;
            if (dist <= 0) {
                a = alpha;          /* inside core — full alpha */
            } else if (dist < r) {
                a = alpha * (uint32_t)(r - dist) / (uint32_t)r;
            } else {
                continue;           /* outside blur margin — transparent */
            }
            if (a == 0) continue;

            /* Read destination pixel, blend 0x000000 shadow over it */
            uint32_t dst;
            if (g_rt) {
                int lx = px2 - g_rt_x, ly2 = py - g_rt_y;
                if (lx < 0 || ly2 < 0 || lx >= g_rt_w || ly2 >= g_rt_h) continue;
                dst = g_rt[ly2 * g_rt_w + lx];
            } else {
                uint8_t  *base  = fb_get_base();
                uint64_t  pitch = fb_get_pitch();
                if (!base) return;
                if ((uint64_t)px2 >= fb_get_width() || (uint64_t)py >= fb_get_height()) continue;
                dst = ((uint32_t *)(base + (uint64_t)py * pitch))[px2];
            }

            uint32_t inv = 255u - a;
            uint8_t rb = (uint8_t)(((dst        & 0xFF) * inv) / 255u);
            uint8_t gb = (uint8_t)((((dst >>  8) & 0xFF) * inv) / 255u);
            uint8_t bb2= (uint8_t)((((dst >> 16) & 0xFF) * inv) / 255u);
            uint32_t blended = 0xFF000000u | ((uint32_t)bb2 << 16) |
                               ((uint32_t)gb << 8) | rb;
            px(px2, py, blended);
        }
    }
}

/*
 * gfx_cursor_show — redraw the cursor at its current position.
 *
 * Called by the compositor at the end of each frame after blitting
 * all window canvases, so the cursor always appears on top.
 * Does NOT save background (assumes compositor already blitted clean pixels).
 */
/*
 * gfx_cursor_show — draw the cursor on the framebuffer.
 *
 * Called by the compositor after blitting the dirty backbuf region to the FB.
 * The blit may have overwritten the cursor area with clean backbuf pixels.
 *
 * We MUST refresh cursor_bg from the backbuf before drawing.  If we skip
 * this step, cursor_bg stays stale: the next gfx_cursor_move() will call
 * cursor_restore_bg() and write the stale (pre-blit) pixels back, leaving a
 * one-frame ghost at the old cursor position — visible as flicker.
 *
 * Reading from g_backbuf_ptr (always cursor-free by design) is correct even
 * when the cursor area was NOT included in the blit: the backbuf still holds
 * the correct background pixels, whereas the FB would hold cursor pixels.
 */
static void cursor_save_bg_from_backbuf(int x, int y) {
    if (!g_backbuf_ptr) {
        cursor_save_bg(x, y);   /* fallback: read from FB if no backbuf */
        return;
    }
    int fw = (int)fb_get_width(), fh = (int)fb_get_height();
    for (int r = 0; r < CUR_H; r++)
        for (int c = 0; c < CUR_W; c++) {
            int fx = x + c, fy = y + r;
            cursor_bg[r * CUR_W + c] = (fx >= 0 && fx < fw && fy >= 0 && fy < fh)
                ? g_backbuf_ptr[(uint64_t)fy * (uint64_t)g_backbuf_sw + fx] : 0;
        }
}

void gfx_cursor_show(void) {
    /* Hardware cursor (VirtIO-GPU overlay plane): the GPU composites the
     * cursor on top of the framebuffer itself — never draw it in software. */
    if (g_hw_cursor_init) return;
    /* Refresh cursor_bg from the cursor-free backbuf so that the next
     * cursor_restore_bg() call writes correct pixels, not stale ones.     */
    cursor_save_bg_from_backbuf(cur_bx(), cur_by());
    cursor_draw_shape(cur_bx(), cur_by());
    cur_visible = 1;
}

/* gfx_cursor_refresh — no-op with the backbuffer pipeline.
 * Previously needed to re-save FB pixels after compositor blit; the backbuffer
 * eliminates that requirement since it always holds cursor-free content. */
void gfx_cursor_refresh(void) { }

int gfx_cursor_get_x(void) { return cur_cx; }
int gfx_cursor_get_y(void) { return cur_cy; }