/*
 * wm.c — OcarinaOs Window Manager  (Phase 12: Compositor / Z-ordering)
 *
 * Changes from Phase 11:
 *   • Global z_stack[]: ordered list of window IDs, index 0 = bottom
 *   • wm_raise() / wm_lower() manipulate the stack
 *   • wm_redraw_all() repaints bottom→top so higher windows overdraw lower
 *   • wm_minimize(): hides window, strips focus, redraws rest
 *   • wm_maximize(): saves geometry, expands to desktop area
 *   • wm_restore(): restores saved geometry
 *   • Maximize button (■) now calls wm_maximize / wm_restore
 *   • Minimize button (–) now calls wm_minimize
 *   • Click on title bar of any window auto-raises it
 *   • erase_window() fills with desktop background colour (0x0A1628)
 *     so removed/moved windows don't leave artefacts
 */

#include "wm.h"
#include "../../hal/gfx.h"
#include "../../hal/fb.h"
#include "../../hal/serial.h"
#include "../../kernel/mm/heap.h"

/* ── Colours ─────────────────────────────────────────────────────────────── */
#define COL_TITLE_ACTIVE    0x1A1A2E
#define COL_TITLE_INACTIVE  0x141420
#define COL_TITLE_TXT       0xE8E8F0
#define COL_TITLE_TXT_DIM   0x505060
#define COL_WIN_BG          0x12121E
#define COL_BORDER_ACTIVE   0x0078D4
#define COL_BORDER_INACTIVE 0x2A2A3A
#define COL_BORDER_INNER    0x1E1E2E
#define COL_CLOSE_BG        0x1A1A2E
#define COL_CLOSE_HOVER     0xC42B1C
#define COL_MINMAX_BG       0x1A1A2E
#define COL_MINMAX_HOVER    0x2D2D42
#define COL_BTN_ICON        0xC0C0D0
#define COL_TITLE_SEP       0x0D0D18
#define COL_DESKTOP_BG      0x080F1C   /* must match desktop.c DESK_BG_TOP   */
#define COL_ERASE           0x080F1C

/* ── Button geometry ─────────────────────────────────────────────────────── */
#define BTN_W  40
#define BTN_H  WM_TITLE_H

/* ── Taskbar height (we clamp maximise below it) ─────────────────────────── */
#define TASKBAR_H  32

/* ── Storage ─────────────────────────────────────────────────────────────── */
static window_t *wins[WM_MAX_WINDOWS];   /* slot → window ptr (NULL = empty) */
static int       z_stack[WM_MAX_WINDOWS];/* z_stack[0]=bottom id, [top-1]=top*/
static int       z_top    = 0;           /* number of windows in stack        */
static int       win_count= 0;
static int       next_id  = 1;

/* drag state */
static int drag_id = -1;
static int drag_ox = 0;
static int drag_oy = 0;

/* ── Tiny utils ──────────────────────────────────────────────────────────── */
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

/* ── Z-stack helpers ─────────────────────────────────────────────────────── */

/* Remove id from z_stack (if present) */
static void z_remove(int id) {
    int found = -1;
    for (int i = 0; i < z_top; i++)
        if (z_stack[i] == id) { found = i; break; }
    if (found < 0) return;
    for (int i = found; i < z_top - 1; i++)
        z_stack[i] = z_stack[i + 1];
    z_top--;
}

/* Push id to top of z_stack */
static void z_push_top(int id) {
    z_remove(id);
    if (z_top < WM_MAX_WINDOWS)
        z_stack[z_top++] = id;
}

/* Push id to bottom of z_stack */
static void z_push_bottom(int id) {
    z_remove(id);
    for (int i = z_top; i > 0; i--)
        z_stack[i] = z_stack[i - 1];
    z_stack[0] = id;
    if (z_top < WM_MAX_WINDOWS) z_top++;
}

/* Sync every window_t.z field to match its actual position in z_stack[].
 * Must be called after any z_push_top / z_push_bottom / z_remove. */
static void z_sync_fields(void) {
    for (int z = 0; z < z_top; z++) {
        int i = find_id(z_stack[z]);
        if (i >= 0) wins[i]->z = z;   /* 0 = bottom, z_top-1 = top */
    }
}

/* ── Button hit helpers ───────────────────────────────────────────────────── */
static int close_btn_x(window_t *w) { return w->x + w->w - BTN_W; }
static int max_btn_x  (window_t *w) { return w->x + w->w - BTN_W * 2; }
static int min_btn_x  (window_t *w) { return w->x + w->w - BTN_W * 3; }

/* ── Draw caption button ─────────────────────────────────────────────────── */
static void draw_caption_btn(int bx, int by, int icon,
                              uint32_t bg, int active) {
    gfx_fill_rect(bx, by, BTN_W, BTN_H, bg);
    uint32_t ic = active ? COL_BTN_ICON : COL_TITLE_TXT_DIM;
    int cx = bx + BTN_W / 2;
    int cy = by + BTN_H / 2;

    if (icon == 0) {
        /* Minimize: –– */
        gfx_hline(cx - 5, cy + 3, 10, ic);
        gfx_hline(cx - 5, cy + 4, 10, ic);
    } else if (icon == 1) {
        /* Maximize / restore: hollow square */
        gfx_draw_rect(cx - 5, cy - 4, 10, 9, ic);
    } else {
        /* Close: × */
        uint8_t  *base  = fb_get_base();
        uint64_t  pitch = fb_get_pitch();
        for (int d = -4; d <= 4; d++) {
            if (cx + d < 0 || cy + d < 0) continue;
            ((uint32_t *)(base + (uint64_t)(cy + d) * pitch))[cx + d] = ic;
            ((uint32_t *)(base + (uint64_t)(cy + d) * pitch))[cx - d] = ic;
            if (d != 0) {
                ((uint32_t *)(base + (uint64_t)(cy + d + 1) * pitch))[cx + d] = ic;
                ((uint32_t *)(base + (uint64_t)(cy + d + 1) * pitch))[cx - d] = ic;
            }
        }
    }
}

/* ── Draw one window chrome + call on_draw ───────────────────────────────── */
static void draw_window(window_t *w) {
    if (!w->visible) return;

    int      active   = w->focused;
    uint32_t title_bg = active ? COL_TITLE_ACTIVE  : COL_TITLE_INACTIVE;
    uint32_t border   = active ? COL_BORDER_ACTIVE : COL_BORDER_INACTIVE;
    uint32_t txt_col  = active ? COL_TITLE_TXT     : COL_TITLE_TXT_DIM;

    /* Outer border */
    gfx_draw_rect(w->x, w->y, w->w, w->h, border);
    /* Inner border */
    gfx_draw_rect(w->x + 1, w->y + 1, w->w - 2, w->h - 2, COL_BORDER_INNER);
    /* Title bar fill */
    gfx_fill_rect(w->x + 2, w->y + 2, w->w - 4, WM_TITLE_H - 2, title_bg);
    /* Separator */
    gfx_hline(w->x + 2, w->y + WM_TITLE_H, w->w - 4, COL_TITLE_SEP);

    /* Caption buttons */
    int by = w->y + 2;
    draw_caption_btn(close_btn_x(w), by, 2,
                     active ? COL_CLOSE_BG  : COL_TITLE_INACTIVE, active);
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

    /* Title text */
    int btn_region = BTN_W * 3 + 4;
    int avail_w    = w->w - 4 - btn_region - 8;
    int title_len  = str_len(w->title);
    int text_w     = title_len * 9;
    int tx         = w->x + 2 + (avail_w - text_w) / 2;
    if (tx < w->x + 6) tx = w->x + 6;
    int ty = w->y + 2 + (WM_TITLE_H - 8) / 2;
    fb_draw_str_at(tx, ty, w->title, txt_col, title_bg);

    /* Maximised indicator: double-square icon hint in title */
    if (w->state == WM_STATE_MAXIMIZED) {
        /* draw tiny overlay square to hint "restore" */
        gfx_draw_rect(max_btn_x(w) + BTN_W/2 - 3,
                      by + BTN_H/2 - 3, 7, 7,
                      active ? COL_BTN_ICON : COL_TITLE_TXT_DIM);
    }

    /* Window body */
    gfx_fill_rect(w->x + 2, w->y + WM_TITLE_H + 1,
                  w->w - 4, w->h - WM_TITLE_H - 3, COL_WIN_BG);

    /* Content */
    if (w->on_draw) w->on_draw(w->userdata);
}

/* ── Erase window area (fill with desktop bg colour) ─────────────────────── */
static void erase_window(window_t *w) {
    gfx_fill_rect(w->x - 2, w->y - 2, w->w + 4, w->h + 4, COL_ERASE);
}

/* ── Focus helper: remove focus from all, set on w ──────────────────────── */
static void set_focus(window_t *w) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i]) wins[i]->focused = 0;
    if (w) w->focused = 1;
}

/* ── Public API ───────────────────────────────────────────────────────────── */

void wm_init(void) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++) wins[i] = (window_t *)0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) z_stack[i] = -1;
    z_top     = 0;
    win_count = 0;
    serial_puts("[WM] Window manager initialized (Phase 12 compositor).\n");
}

int wm_open(const char *title, int x, int y, int w, int h) {
    int slot = find_slot();
    if (slot < 0) return -1;

    window_t *win = (window_t *)kmalloc(sizeof(window_t));
    if (!win) return -1;

    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    if (x + w > sw - 2) x = sw - w - 2;
    if (y + h > sh - 2) y = sh - h - 2;
    if (x < 2) x = 2;
    if (y < 2) y = 2;

    win->id       = next_id++;
    win->x        = x;  win->y = y;
    win->w        = w;  win->h = h;
    win->saved_x  = x;  win->saved_y = y;
    win->saved_w  = w;  win->saved_h = h;
    win->visible  = 1;
    win->state    = WM_STATE_NORMAL;
    win->on_draw  = (void *)0;
    win->userdata = (void *)0;

    str_copy(win->title, title, (int)sizeof(win->title));
    wins[slot] = win;
    win_count++;

    set_focus(win);
    z_push_top(win->id);
    z_sync_fields();

    draw_window(win);
    return win->id;
}

void wm_close(int id) {
    int i = find_id(id);
    if (i < 0) return;
    window_t *w = wins[i];
    if (w->visible) erase_window(w);
    z_remove(id);
    z_sync_fields();
    kfree(w);
    wins[i] = (window_t *)0;
    win_count--;
    /* Focus the new top window */
    if (z_top > 0) {
        int top_id = z_stack[z_top - 1];
        int ti = find_id(top_id);
        if (ti >= 0) {
            wins[ti]->focused = 1;
        }
    }
    wm_redraw_all();
}

/* ── Minimize ─────────────────────────────────────────────────────────────── */
void wm_minimize(int id) {
    int i = find_id(id);
    if (i < 0) return;
    window_t *w = wins[i];
    if (w->state == WM_STATE_MINIMIZED) return;

    erase_window(w);
    w->visible = 0;
    w->state   = WM_STATE_MINIMIZED;
    z_remove(id);
    z_sync_fields();

    /* Focus next window on top */
    set_focus((window_t *)0);
    if (z_top > 0) {
        int ti = find_id(z_stack[z_top - 1]);
        if (ti >= 0) wins[ti]->focused = 1;
    }
    wm_redraw_all();
}

/* ── Maximize ─────────────────────────────────────────────────────────────── */
void wm_maximize(int id) {
    int i = find_id(id);
    if (i < 0) return;
    window_t *w = wins[i];
    if (w->state == WM_STATE_MAXIMIZED) return;

    /* Save current geometry */
    w->saved_x = w->x;  w->saved_y = w->y;
    w->saved_w = w->w;  w->saved_h = w->h;
    w->state   = WM_STATE_MAXIMIZED;

    /* Expand to full desktop (above taskbar) */
    int sw = (int)fb_get_width();
    int sh = (int)fb_get_height();
    w->x = 0;
    w->y = 0;
    w->w = sw;
    w->h = sh - TASKBAR_H;
    w->visible = 1;

    set_focus(w);
    z_push_top(id);
    z_sync_fields();
    wm_redraw_all();
}

/* ── Restore ─────────────────────────────────────────────────────────────── */
void wm_restore(int id) {
    int i = find_id(id);
    if (i < 0) return;
    window_t *w = wins[i];

    if (w->state == WM_STATE_MINIMIZED) {
        /* Un-minimise: restore saved geometry */
        w->x = w->saved_x;  w->y = w->saved_y;
        w->w = w->saved_w;  w->h = w->saved_h;
        w->visible = 1;
        w->state   = WM_STATE_NORMAL;
        set_focus(w);
        z_push_top(id);
        z_sync_fields();
        wm_redraw_all();
        return;
    }

    if (w->state == WM_STATE_MAXIMIZED) {
        erase_window(w);
        w->x = w->saved_x;  w->y = w->saved_y;
        w->w = w->saved_w;  w->h = w->saved_h;
        w->state = WM_STATE_NORMAL;
        set_focus(w);
        z_push_top(id);
        z_sync_fields();
        wm_redraw_all();
    }
}

/* ── Z-order ─────────────────────────────────────────────────────────────── */
void wm_raise(int id) {
    int i = find_id(id);
    if (i < 0) return;
    set_focus(wins[i]);
    z_push_top(id);
    z_sync_fields();
    wm_redraw_all();
}

void wm_lower(int id) {
    int i = find_id(id);
    if (i < 0) return;
    wins[i]->focused = 0;
    z_push_bottom(id);
    z_sync_fields();
    /* focus new top */
    if (z_top > 0) {
        int ti = find_id(z_stack[z_top - 1]);
        if (ti >= 0) wins[ti]->focused = 1;
    }
    wm_redraw_all();
}

/* ── Redraw ──────────────────────────────────────────────────────────────── */
void wm_redraw(int id) {
    int i = find_id(id);
    if (i >= 0 && wins[i]->visible) draw_window(wins[i]);
}

/*
 * Composite all visible windows in Z order: bottom → top.
 * This ensures higher windows correctly overdraw lower ones.
 */
void wm_redraw_all(void) {
    for (int z = 0; z < z_top; z++) {
        int i = find_id(z_stack[z]);
        if (i >= 0 && wins[i]->visible)
            draw_window(wins[i]);
    }
}

/* ── Input routing ───────────────────────────────────────────────────────── */

void wm_handle_click(int mx, int my, uint8_t btn) {
    if (!(btn & 0x01)) return;

    /* Hit-test from top of z-stack downward */
    for (int z = z_top - 1; z >= 0; z--) {
        int i = find_id(z_stack[z]);
        if (i < 0) continue;
        window_t *w = wins[i];
        if (!w->visible) continue;
        if (mx < w->x || mx >= w->x + w->w) continue;
        if (my < w->y || my >= w->y + w->h) continue;

        /* ── Close button ── */
        if (mx >= close_btn_x(w) &&
            mx <  close_btn_x(w) + BTN_W &&
            my >= w->y && my < w->y + WM_TITLE_H) {
            drag_id = -1;
            wm_close(w->id);
            return;
        }

        /* ── Maximize / restore button ── */
        if (mx >= max_btn_x(w) &&
            mx <  max_btn_x(w) + BTN_W &&
            my >= w->y && my < w->y + WM_TITLE_H) {
            if (w->state == WM_STATE_MAXIMIZED)
                wm_restore(w->id);
            else
                wm_maximize(w->id);
            return;
        }

        /* ── Minimize button ── */
        if (mx >= min_btn_x(w) &&
            mx <  min_btn_x(w) + BTN_W &&
            my >= w->y && my < w->y + WM_TITLE_H) {
            wm_minimize(w->id);
            return;
        }

        /* ── Raise + focus on any other click ── */
        set_focus(w);
        z_push_top(w->id);
        z_sync_fields();

        /* ── Drag from title bar (not on buttons) ── */
        if (my < w->y + WM_TITLE_H && mx < min_btn_x(w) &&
            w->state != WM_STATE_MAXIMIZED) {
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
    if (drag_id < 0  || !(buttons & 0x01)) return;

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

/* ── Queries ─────────────────────────────────────────────────────────────── */
window_t *wm_get(int id) {
    int i = find_id(id);
    return i >= 0 ? wins[i] : (window_t *)0;
}
int wm_count(void) { return win_count; }
window_t *wm_get_by_index(int i) {
    return (i >= 0 && i < WM_MAX_WINDOWS) ? wins[i] : (window_t *)0;
}
int wm_focused_id(void) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i] && wins[i]->focused) return wins[i]->id;
    return -1;
}