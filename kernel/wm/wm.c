/*
 * kernel/wm/wm.c — OcarinaOs window manager  (P5)
 *
 * Windows own compositor surfaces.  All visual changes (move, resize,
 * minimize, maximize) operate on the surface rather than the framebuffer.
 * compositor_flush() in the desktop event loop performs the actual blit.
 */

#include "wm.h"
#include "../gui/surface.h"
#include "../gui/compositor.h"
#include "display/fb.h"
#include "platform/serial.h"
#include "../../kernel/mm/heap.h"
#include <stdint.h>
#include <stddef.h>

/* ── Global window list (z-stack) ────────────────────────────────────────── */
#define WM_MAX_WINDOWS  64

static wm_window_t *g_windows[WM_MAX_WINDOWS];
static int          g_win_count = 0;
static int          g_next_id   = 1;
static int          g_screen_w  = 0;
static int          g_screen_h  = 0;

/* ── Init ────────────────────────────────────────────────────────────────── */

void wm_init(void)
{
    g_screen_w = (int)fb_get_width();
    g_screen_h = (int)fb_get_height();
    g_win_count = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) g_windows[i] = NULL;
    serial_puts("[WM] Init.\n");
}

/* ── String helper ───────────────────────────────────────────────────────── */
static void wm_strncpy(char *dst, const char *src, int n)
{
    int i = 0;
    while (i < n - 1 && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

wm_window_t *wm_open(const char *title,
                      int x, int y, int w, int h,
                      uint32_t flags)
{
    if (g_win_count >= WM_MAX_WINDOWS) {
        serial_puts("[WM] Window table full.\n");
        return NULL;
    }

    wm_window_t *win = (wm_window_t *)kmalloc(sizeof(wm_window_t));
    if (!win) { serial_puts("[WM] OOM for window.\n"); return NULL; }

    win->id        = g_next_id++;
    win->x = x; win->y = y; win->w = w; win->h = h;
    win->z         = g_win_count;   /* new window on top */
    win->visible   = 1;
    win->minimized = 0;
    win->maximized = 0;
    win->drag_active = 0;
    win->drag_ox = 0; win->drag_oy = 0;
    win->saved_x = x; win->saved_y = y;
    win->saved_w = w; win->saved_h = h;
    win->flags     = flags;
    win->next      = NULL;
    win->userdata  = NULL;
    win->on_click  = NULL;
    win->on_hover  = NULL;
    win->title_fg  = 0xFFFFFFFF;
    win->title_bg  = 0xFF1A1A2E;

    wm_strncpy(win->title, title ? title : "Window", 64);

    /* ★ P5: allocate compositor surface for this window's client area */
    win->surface = surface_create(x, y, w, h, win->z, BLEND_ALPHA);
    if (!win->surface) {
        serial_puts("[WM] Surface alloc failed for window.\n");
        kfree(win);
        return NULL;
    }

    g_windows[g_win_count++] = win;
    serial_puts("[WM] Window opened: ");
    serial_puts(win->title);
    serial_puts("\n");
    return win;
}

void wm_close(wm_window_t *win)
{
    if (!win) return;
    for (int i = 0; i < g_win_count; i++) {
        if (g_windows[i] == win) {
            if (win->surface) surface_destroy(win->surface);
            kfree(win);
            for (int j = i; j < g_win_count - 1; j++)
                g_windows[j] = g_windows[j + 1];
            g_windows[--g_win_count] = NULL;
            return;
        }
    }
}

/* ── Compositing ─────────────────────────────────────────────────────────── */

void wm_redraw(void)
{
    /* Mark every window surface dirty — compositor_flush() will re-blit all */
    for (int i = 0; i < g_win_count; i++) {
        wm_window_t *win = g_windows[i];
        if (win && win->surface) surface_mark_dirty(win->surface);
    }
}

/* ── Window operations ───────────────────────────────────────────────────── */

void wm_move(wm_window_t *win, int new_x, int new_y)
{
    if (!win) return;
    win->x = new_x; win->y = new_y;
    if (win->surface) {
        win->surface->x = new_x;
        win->surface->y = new_y;
        surface_mark_dirty(win->surface);
    }
}

void wm_resize(wm_window_t *win, int new_w, int new_h)
{
    if (!win || new_w <= 0 || new_h <= 0) return;

    /* Destroy old surface, allocate new one at new dimensions */
    if (win->surface) surface_destroy(win->surface);
    win->w = new_w; win->h = new_h;
    win->surface = surface_create(win->x, win->y, new_w, new_h, win->z, BLEND_ALPHA);
    /* Caller must redraw window contents into the new surface */
}

void wm_minimize(wm_window_t *win)
{
    if (!win) return;
    win->minimized = 1;
    win->visible   = 0;
    if (win->surface) {
        win->surface->visible = 0;
        surface_mark_dirty(win->surface);
    }
}

void wm_restore(wm_window_t *win)
{
    if (!win) return;
    if (win->maximized) {
        /* restore to saved geometry */
        wm_resize(win, win->saved_w, win->saved_h);
        wm_move(win, win->saved_x, win->saved_y);
        win->maximized = 0;
    }
    win->minimized = 0;
    win->visible   = 1;
    if (win->surface) {
        win->surface->visible = 1;
        surface_mark_dirty(win->surface);
    }
}

void wm_maximize(wm_window_t *win)
{
    if (!win || win->maximized) return;
    win->saved_x = win->x; win->saved_y = win->y;
    win->saved_w = win->w; win->saved_h = win->h;
    win->maximized = 1;
    wm_move(win, 0, 0);
    wm_resize(win, g_screen_w, g_screen_h);
}

void wm_raise(wm_window_t *win)
{
    if (!win) return;
    /* Find highest current z */
    int max_z = 0;
    for (int i = 0; i < g_win_count; i++)
        if (g_windows[i] && g_windows[i]->z > max_z) max_z = g_windows[i]->z;
    win->z = max_z + 1;
    if (win->surface) win->surface->z = win->z;
    /* No immediate redraw needed — sort happens inside compositor_flush */
}

/* ── Hit test ────────────────────────────────────────────────────────────── */

wm_window_t *wm_hit(int x, int y)
{
    wm_window_t *top = NULL;
    int top_z = -1;
    for (int i = 0; i < g_win_count; i++) {
        wm_window_t *w = g_windows[i];
        if (!w || !w->visible) continue;
        if (x >= w->x && x < w->x + w->w &&
            y >= w->y && y < w->y + w->h) {
            if (w->z > top_z) { top_z = w->z; top = w; }
        }
    }
    return top;
}

/* ── Mouse handling ──────────────────────────────────────────────────────── */

static wm_window_t *g_drag_win  = NULL;
static int          g_last_btn  = 0;

#define TITLEBAR_H  24   /* pixels reserved for title bar at top of window */

void wm_handle_mouse(int x, int y, int buttons)
{
    int pressed  = buttons & 1;
    int was_down = g_last_btn & 1;
    g_last_btn = buttons;

    if (pressed && !was_down) {
        /* Button down — hit test, raise, start drag if in title bar */
        wm_window_t *hit = wm_hit(x, y);
        if (hit) {
            wm_raise(hit);
            int in_titlebar = !(hit->flags & WM_FLAG_NO_TITLEBAR) &&
                              (y >= hit->y && y < hit->y + TITLEBAR_H);
            if (in_titlebar) {
                g_drag_win    = hit;
                hit->drag_active = 1;
                hit->drag_ox  = x - hit->x;
                hit->drag_oy  = y - hit->y;
            } else if (hit->on_click) {
                /* Route body click to the window's callback */
                hit->on_click(hit->userdata, x, y, 1);
            }
        }
    }

    if (!pressed && was_down) {
        /* Button up — end drag */
        if (g_drag_win) {
            g_drag_win->drag_active = 0;
            g_drag_win = NULL;
        }
    }

    if (pressed && g_drag_win) {
        /* Drag — move window surface, no fb writes */
        int new_x = x - g_drag_win->drag_ox;
        int new_y = y - g_drag_win->drag_oy;
        wm_move(g_drag_win, new_x, new_y);
    }

    /* Hover — notify top window under cursor */
    if (!pressed) {
        wm_window_t *top = wm_hit(x, y);
        if (top && top->on_hover) top->on_hover(top->userdata, x, y);
    }
}

/* ── main.c-compatible aliases ───────────────────────────────────────────── */

/* Called via mouse_set_button_handler — fires on press edge only.
 * 'pressed' is a bitmask of newly-pressed buttons (bit0=left). */
void wm_handle_click(int x, int y, uint8_t pressed)
{
    wm_handle_mouse(x, y, (int)pressed);
}

/* Called via mouse_set_move_handler — fires on every mouse packet.
 * 'buttons' is the currently-held bitmask. */
void wm_handle_move(int x, int y, uint8_t buttons)
{
    wm_handle_mouse(x, y, (int)buttons);
}

/* ── Accessors ───────────────────────────────────────────────────────────── */
int wm_window_count(void) { return g_win_count; }