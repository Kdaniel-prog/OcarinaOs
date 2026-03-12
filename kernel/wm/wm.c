#include "wm.h"
#include "../../hal/gfx.h"
#include "../../hal/fb.h"
#include "../../hal/serial.h"
#include "../../kernel/mm/heap.h"

/* ── Colours ─────────────────────────────────────────────────────────────── */
#define COL_TITLE_ACTIVE    0x2266BB
#define COL_TITLE_INACTIVE  0x303045
#define COL_TITLE_TXT       0xF0F0F0
#define COL_WIN_BG          0x181825
#define COL_BORDER_ACTIVE   0x3388DD
#define COL_BORDER_INACTIVE 0x404055
#define COL_CLOSE_BTN       0xBB3333
#define COL_CLOSE_HOVER     0xFF5555

/* ── State ────────────────────────────────────────────────────────────────── */
static window_t *wins[WM_MAX_WINDOWS];
static int       win_count = 0;
static int       next_id   = 1;

/* Drag state (-1 = not dragging) */
static int drag_id = -1;
static int drag_ox = 0;   /* cursor X offset from window origin at drag start */
static int drag_oy = 0;   /* cursor Y offset from window origin at drag start */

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

/* ── Drawing ─────────────────────────────────────────────────────────────── */

static void draw_window(window_t *w) {
    uint32_t title_bg = w->focused ? COL_TITLE_ACTIVE   : COL_TITLE_INACTIVE;
    uint32_t border   = w->focused ? COL_BORDER_ACTIVE  : COL_BORDER_INACTIVE;

    /* Window body */
    gfx_fill_rect(w->x, w->y + WM_TITLE_H,
                  w->w, w->h - WM_TITLE_H, COL_WIN_BG);

    /* Title bar */
    gfx_fill_rect(w->x, w->y, w->w, WM_TITLE_H, title_bg);

    /* Title text (5px from left, vertically centered) */
    fb_draw_str_at(w->x + 6, w->y + (WM_TITLE_H - 8) / 2,
                   w->title, COL_TITLE_TXT, title_bg);

    /* Close button (red square, top-right)s */
    int bx = w->x + w->w - 16;
    int by = w->y + 2;
    gfx_fill_rect(bx, by, 14, 14, COL_CLOSE_BTN);
    gfx_draw_rect(bx, by, 14, 14, 0xFF9999);
    /* 'x' mark */
    fb_draw_char_at(bx + 3, by + 3, 'x', 0xFFFFFF, COL_CLOSE_BTN);

    /* Border */
    gfx_draw_rect(w->x, w->y, w->w, w->h, border);

    /* Custom content callback (e.g. terminal repaints itself here) */
    if (w->on_draw) w->on_draw(w->userdata);
}

static void erase_window(window_t *w) {
    gfx_fill_rect(w->x, w->y, w->w, w->h, FB_COL_BG);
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

    win->id       = next_id++;
    win->x        = x;  win->y = y;
    win->w        = w;  win->h = h;
    win->visible  = 1;
    win->focused  = 1;
    win->on_draw  = (void*)0;
    win->userdata = (void*)0;

    /* Unfocus all others */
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
    if (!(btn & 0x01)) return;   /* only left button */

    /* Iterate in reverse (top of stack = last opened) */
    for (int i = WM_MAX_WINDOWS - 1; i >= 0; i--) {
        window_t *w = wins[i];
        if (!w || !w->visible) continue;

        /* Hit-test the whole window */
        if (mx < w->x || mx >= w->x + w->w) continue;
        if (my < w->y || my >= w->y + w->h) continue;

        /* Close button? */
        int bx = w->x + w->w - 16;
        int by = w->y + 2;
        if (mx >= bx && mx < bx + 14 && my >= by && my < by + 14) {
            drag_id = -1;
            wm_close(w->id);
            return;
        }

        /* Focus this window, unfocus others */
        for (int j = 0; j < WM_MAX_WINDOWS; j++)
            if (wins[j]) wins[j]->focused = 0;
        w->focused = 1;

        /* Start drag if click is on the title bar */
        if (my < w->y + WM_TITLE_H) {
            drag_id = w->id;
            drag_ox  = mx - w->x;
            drag_oy  = my - w->y;
        }

        wm_redraw_all();
        return;
    }
}

void wm_handle_move(int mx, int my, uint8_t buttons) {
    /* Cancel drag if left button was released */
    if (drag_id >= 0 && !(buttons & 0x01)) {
        drag_id = -1;
        return;
    }
    if (drag_id < 0 || !(buttons & 0x01)) return;

    int i = find_id(drag_id);
    if (i < 0) { drag_id = -1; return; }
    window_t *w = wins[i];

    int new_x = mx - drag_ox;
    int new_y = my - drag_oy;

    /* Clamp: title bar must stay fully on screen vertically;
     * allow partial off-screen horizontally but keep >=20px visible. */
    if (new_y < 0) new_y = 0;
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    if (new_x + w->w < 20)          new_x = 20 - w->w;
    if (new_x > sw - 20)            new_x = sw - 20;
    if (new_y > sh - WM_TITLE_H)    new_y = sh - WM_TITLE_H;

    if (new_x == w->x && new_y == w->y) return;   /* no change */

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
