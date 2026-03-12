#include "wm.h"
#include "../../hal/gfx.h"
#include "../../hal/fb.h"
#include "../../hal/serial.h"
#include "../../kernel/mm/heap.h"

/* ── Colours ─────────────────────────────────────────────────────────────── */
#define COL_TITLE_ACTIVE    0x1A1A2E   /* dark navy title bar (active)         */
#define COL_TITLE_INACTIVE  0x141420   /* darker, desaturated (inactive)       */
#define COL_TITLE_TXT       0xE8E8F0   /* near-white title text                */
#define COL_TITLE_TXT_DIM   0x505060   /* dimmed title text (inactive)         */
#define COL_WIN_BG          0x12121E   /* window body background               */
#define COL_BORDER_ACTIVE   0x0078D4   /* Win11 blue accent border             */
#define COL_BORDER_INACTIVE 0x2A2A3A   /* subtle dark border                   */
#define COL_BORDER_INNER    0x1E1E2E   /* inner 1px inset line                 */
#define COL_CLOSE_BG        0x1A1A2E   /* close button rest state              */
#define COL_CLOSE_HOVER     0xC42B1C   /* close button red (Win11)             */
#define COL_MINMAX_BG       0x1A1A2E   /* min/max button rest state            */
#define COL_MINMAX_HOVER    0x2D2D42   /* min/max button hover                 */
#define COL_BTN_ICON        0xC0C0D0   /* button icon colour                   */
#define COL_TITLE_SEP       0x0D0D18   /* 1px separator below title bar        */

/* Button geometry */
#define BTN_W   40
#define BTN_H   WM_TITLE_H

/* ── State ────────────────────────────────────────────────────────────────── */
static window_t *wins[WM_MAX_WINDOWS];
static int       win_count = 0;
static int       next_id   = 1;

static int drag_id = -1;
static int drag_ox = 0;
static int drag_oy = 0;

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static int find_slot(void) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (!wins[i]) return i;
    return -1;
}

static int find_id(int id) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i] && wins[i]->id == id) return i;
    return -1;
}

static void str_copy(char *dst, const char *src, int max) {
    int i = 0;
    while (i < max - 1 && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static int str_len(const char *s) {
    int n = 0; while (s[n]) n++; return n;
}

/* ── Button hit helpers ───────────────────────────────────────────────────── */

static int close_btn_x(window_t *w) { return w->x + w->w - BTN_W; }
static int max_btn_x  (window_t *w) { return w->x + w->w - BTN_W * 2; }
static int min_btn_x  (window_t *w) { return w->x + w->w - BTN_W * 3; }

/* ── Draw a single caption button ────────────────────────────────────────── */
/* icon: 0=minimize  1=maximize  2=close */
static void draw_caption_btn(int bx, int by, int icon,
                              uint32_t bg, int active) {
    gfx_fill_rect(bx, by, BTN_W, BTN_H, bg);

    uint32_t ic = active ? COL_BTN_ICON : COL_TITLE_TXT_DIM;
    int cx = bx + BTN_W / 2;
    int cy = by + BTN_H / 2;

    if (icon == 0) {
        /* Minimize: horizontal bar */
        gfx_hline(cx - 5, cy + 3, 10, ic);
        gfx_hline(cx - 5, cy + 4, 10, ic);
    } else if (icon == 1) {
        /* Maximize: hollow square */
        gfx_draw_rect(cx - 5, cy - 4, 10, 9, ic);
    } else {
        /* Close: X  */
        uint8_t *base  = fb_get_base();
        uint64_t pitch = fb_get_pitch();
        for (int d = -4; d <= 4; d++) {
            if (cx + d < 0 || cy + d < 0) continue;
            ((uint32_t *)(base + (uint64_t)(cy + d) * pitch))[cx + d] = ic;
            ((uint32_t *)(base + (uint64_t)(cy + d) * pitch))[cx - d] = ic;
            if (d != 0) {  /* thicker: offset by 1 */
                ((uint32_t *)(base + (uint64_t)(cy + d + 1) * pitch))[cx + d] = ic;
                ((uint32_t *)(base + (uint64_t)(cy + d + 1) * pitch))[cx - d] = ic;
            }
        }
    }
}

/* ── Full window draw ─────────────────────────────────────────────────────── */

static void draw_window(window_t *w) {
    int active = w->focused;
    uint32_t title_bg  = active ? COL_TITLE_ACTIVE   : COL_TITLE_INACTIVE;
    uint32_t border    = active ? COL_BORDER_ACTIVE  : COL_BORDER_INACTIVE;
    uint32_t txt_col   = active ? COL_TITLE_TXT      : COL_TITLE_TXT_DIM;

    /* ── Outer border (1px, accent colour) ── */
    gfx_draw_rect(w->x, w->y, w->w, w->h, border);

    /* ── Inner border (1px inset, dark) ── */
    gfx_draw_rect(w->x + 1, w->y + 1, w->w - 2, w->h - 2, COL_BORDER_INNER);

    /* ── Title bar fill ── */
    gfx_fill_rect(w->x + 2, w->y + 2,
                  w->w - 4, WM_TITLE_H - 2, title_bg);

    /* ── 1px separator below title bar ── */
    gfx_hline(w->x + 2, w->y + WM_TITLE_H, w->w - 4, COL_TITLE_SEP);

    /* ── Caption buttons (right-aligned) ── */
    int by = w->y + 2;
    draw_caption_btn(close_btn_x(w), by, 2,
                     active ? COL_CLOSE_BG : COL_TITLE_INACTIVE, active);
    draw_caption_btn(max_btn_x(w),   by, 1,
                     active ? COL_MINMAX_BG : COL_TITLE_INACTIVE, active);
    draw_caption_btn(min_btn_x(w),   by, 0,
                     active ? COL_MINMAX_BG : COL_TITLE_INACTIVE, active);

    /* Vertical separator before buttons */
    if (active) {
        int sx = min_btn_x(w) - 1;
        for (int dy = 6; dy < WM_TITLE_H - 6; dy++)
            ((uint32_t *)(fb_get_base() +
                (uint64_t)(w->y + 2 + dy) * fb_get_pitch()))[sx] = 0x2A2A3E;
    }

    /* ── Title text — centred in the title bar, left of buttons ── */
    int btn_region = BTN_W * 3 + 4;
    int avail_w    = w->w - 4 - btn_region - 8;  /* room for text */
    int title_len  = str_len(w->title);
    int text_w     = title_len * 9;               /* FB_CHAR_W = 9 */
    int tx = w->x + 2 + (avail_w - text_w) / 2;
    if (tx < w->x + 6) tx = w->x + 6;
    int ty = w->y + 2 + (WM_TITLE_H - 8) / 2;
    fb_draw_str_at(tx, ty, w->title, txt_col, title_bg);

    /* ── Window body ── */
    gfx_fill_rect(w->x + 2, w->y + WM_TITLE_H + 1,
                  w->w - 4, w->h - WM_TITLE_H - 3, COL_WIN_BG);

    /* ── Content callback ── */
    if (w->on_draw) w->on_draw(w->userdata);
}

static void erase_window(window_t *w) {
    /* Erase 2px outside to clean up the border */
    gfx_fill_rect(w->x - 2, w->y - 2, w->w + 4, w->h + 4, 0x0A1628);
}

/* ── Public API ───────────────────────────────────────────────────────────── */

void wm_init(void) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++) wins[i] = (window_t*)0;
    win_count = 0;
    serial_puts("[WM] Window manager initialized.\n");
}

int wm_open(const char *title, int x, int y, int w, int h) {
    int slot = find_slot();
    if (slot < 0) return -1;

    window_t *win = (window_t *)kmalloc(sizeof(window_t));
    if (!win) return -1;

    /* Clamp position so window is always fully on screen */
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    if (x + w > sw - 2) x = sw - w - 2;
    if (y + h > sh - 2) y = sh - h - 2;
    if (x < 2) x = 2;
    if (y < 2) y = 2;

    win->id       = next_id++;
    win->x        = x;  win->y = y;
    win->w        = w;  win->h = h;
    win->visible  = 1;
    win->focused  = 1;
    win->on_draw  = (void*)0;
    win->userdata = (void*)0;

    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i]) wins[i]->focused = 0;

    str_copy(win->title, title, (int)sizeof(win->title));
    wins[slot] = win;
    win_count++;

    draw_window(win);
    return win->id;
}

void wm_close(int id) {
    int i = find_id(id);
    if (i < 0) return;
    erase_window(wins[i]);
    kfree(wins[i]);
    wins[i] = (window_t*)0;
    win_count--;
}

void wm_redraw(int id) {
    int i = find_id(id);
    if (i >= 0) draw_window(wins[i]);
}

void wm_redraw_all(void) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i] && wins[i]->visible) draw_window(wins[i]);
}

void wm_handle_click(int mx, int my, uint8_t btn) {
    if (!(btn & 0x01)) return;

    for (int i = WM_MAX_WINDOWS - 1; i >= 0; i--) {
        window_t *w = wins[i];
        if (!w || !w->visible) continue;
        if (mx < w->x || mx >= w->x + w->w) continue;
        if (my < w->y || my >= w->y + w->h) continue;

        /* Close button */
        if (mx >= close_btn_x(w) && mx < close_btn_x(w) + BTN_W &&
            my >= w->y && my < w->y + WM_TITLE_H) {
            drag_id = -1;
            wm_close(w->id);
            return;
        }

        /* Focus */
        for (int j = 0; j < WM_MAX_WINDOWS; j++)
            if (wins[j]) wins[j]->focused = 0;
        w->focused = 1;

        /* Drag from title bar (but not on buttons) */
        if (my < w->y + WM_TITLE_H && mx < min_btn_x(w)) {
            drag_id = w->id;
            drag_ox = mx - w->x;
            drag_oy = my - w->y;
        }

        wm_redraw_all();
        return;
    }
}

void wm_handle_move(int mx, int my, uint8_t buttons) {
    if (drag_id >= 0 && !(buttons & 0x01)) { drag_id = -1; return; }
    if (drag_id < 0 || !(buttons & 0x01)) return;

    int i = find_id(drag_id);
    if (i < 0) { drag_id = -1; return; }
    window_t *w = wins[i];

    int new_x = mx - drag_ox;
    int new_y = my - drag_oy;

    if (new_y < 0) new_y = 0;
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    if (new_x + w->w < 20)       new_x = 20 - w->w;
    if (new_x > sw - 20)         new_x = sw - 20;
    if (new_y > sh - WM_TITLE_H) new_y = sh - WM_TITLE_H;

    if (new_x == w->x && new_y == w->y) return;

    erase_window(w);
    w->x = new_x;
    w->y = new_y;
    wm_redraw_all();
}

window_t *wm_get(int id) {
    int i = find_id(id); return i >= 0 ? wins[i] : (window_t*)0;
}
int       wm_count(void)         { return win_count; }
window_t *wm_get_by_index(int i) { return (i >= 0 && i < WM_MAX_WINDOWS) ? wins[i] : (window_t*)0; }