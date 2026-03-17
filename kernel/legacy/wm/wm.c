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
#include "display/gfx.h"
#include "display/font_atlas.h"
#include "platform/serial.h"
#include "../../kernel/mm/heap.h"
#include <stdint.h>
#include <stddef.h>

/* ── Global window list (z-stack) ────────────────────────────────────────── */
#define WM_MAX_WINDOWS  64

/* Button geometry — macOS-style, left side */
#define BTN_R        8    /* circle radius                            */
#define BTN_CLOSE_LX 16   /* close btn center X offset from win left  */
#define BTN_MIN_LX   32   /* minimize btn center X offset from win left */
#define BTN_MAX_LX   48   /* maximize btn center X offset from win left */
/* Minimum window size when resizing */
#define WM_MIN_W  260
#define WM_MIN_H  140
/* Resize border thickness (pixels) */
#define RESIZE_BORDER 6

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

/* ── Title bar drawing ───────────────────────────────────────────────────── */

void wm_draw_titlebar(wm_window_t *win)
{
    if (!win || !win->surface || (win->flags & WM_FLAG_NO_TITLEBAR)) return;

    gfx_push_target(win->surface->pixels, win->x, win->y, win->w, win->h);

    int x = win->x, y = win->y, w = win->w;
    int th = WM_TITLEBAR_H;

    /* Background — frosted dark */
    gfx_fill_gradient_v(x, y, w, th, 0x252836, 0x1C1F2E);
    /* Bottom separator line */
    gfx_fill_rect(x, y + th - 1, w, 1, 0x3A3F58);

    /* ── Buttons on LEFT (macOS style) ── */
    int cy = y + th / 2;

    /* Close — red */
    int ccx = x + BTN_CLOSE_LX;
    gfx_fill_ellipse(ccx, cy, BTN_R, BTN_R, 0xFF5F57);
    gfx_draw_ellipse(ccx, cy, BTN_R, BTN_R, 0xE0443D);
    /* × symbol */
    gfx_fill_rect(ccx-3, cy-1, 6, 2, 0xC0392B);
    gfx_fill_rect(ccx-1, cy-3, 2, 6, 0xC0392B);

    /* Minimize — yellow */
    int mcx = x + BTN_MIN_LX;
    gfx_fill_ellipse(mcx, cy, BTN_R, BTN_R, 0xFFBD2E);
    gfx_draw_ellipse(mcx, cy, BTN_R, BTN_R, 0xD09520);
    /* – symbol */
    gfx_fill_rect(mcx-4, cy, 8, 2, 0xA07010);

    /* Maximize — green */
    int xcx = x + BTN_MAX_LX;
    gfx_fill_ellipse(xcx, cy, BTN_R, BTN_R, 0x28C840);
    gfx_draw_ellipse(xcx, cy, BTN_R, BTN_R, 0x1EA030);
    /* + symbol */
    gfx_fill_rect(xcx-4, cy, 8, 2, 0x107018);
    gfx_fill_rect(xcx-1, cy-3, 2, 6, 0x107018);

    /* ── Title — centered ── */
    int fh = font_atlas_glyph_h(12);
    if (fh <= 0) fh = 14;
    int tw = font_atlas_str_w(win->title, 12);
    int tx = x + (w - tw) / 2;
    font_atlas_draw_str(tx, y + (th - fh) / 2, win->title, 0xD8DEF0, 0xFF000000u, 12);

    gfx_pop_target();
    surface_mark_dirty(win->surface);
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
    win->on_click         = NULL;
    win->on_hover         = NULL;
    win->on_key           = NULL;
    win->on_close         = NULL;
    win->on_close_notify  = NULL;
    win->on_resize        = NULL;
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

    /* Draw title bar into the surface immediately */
    wm_draw_titlebar(win);

    serial_puts("[WM] Window opened: ");
    serial_puts(win->title);
    serial_puts("\n");
    return win;
}

void wm_close(wm_window_t *win)
{
    if (!win) return;
    /* Fire close callbacks before freeing */
    if (win->on_close_notify) win->on_close_notify(win->id);
    if (win->on_close)        win->on_close(win->userdata);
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

static wm_window_t *g_drag_win   = NULL;
static wm_window_t *g_resize_win = NULL;
static int          g_resize_edge = 0;   /* bits: 1=L 2=R 4=T 8=B */
static int          g_resize_sx, g_resize_sy;
static int          g_resize_swx, g_resize_swy, g_resize_sww, g_resize_swh;
static int          g_last_btn   = 0;

/* Returns resize-edge bitmask (0 = not on edge) */
static int wm_get_resize_edge(wm_window_t *w, int x, int y)
{
    if (!w || (w->flags & WM_FLAG_NO_TITLEBAR)) return 0;
    if (x < w->x || x >= w->x + w->w) return 0;
    if (y < w->y || y >= w->y + w->h) return 0;
    int edge = 0;
    if (x < w->x + RESIZE_BORDER)          edge |= 1; /* left  */
    if (x >= w->x + w->w - RESIZE_BORDER)  edge |= 2; /* right */
    if (y < w->y + RESIZE_BORDER)          edge |= 4; /* top   */
    if (y >= w->y + w->h - RESIZE_BORDER)  edge |= 8; /* bottom*/
    return edge;
}

void wm_handle_mouse(int x, int y, int buttons)
{
    int pressed  = buttons & 1;
    int was_down = g_last_btn & 1;
    g_last_btn = buttons;

    /* ── Button released ── */
    if (!pressed && was_down) {
        if (g_drag_win)   { g_drag_win->drag_active = 0; g_drag_win = NULL; }
        if (g_resize_win) { g_resize_win = NULL; g_resize_edge = 0; }
    }

    /* ── Resize drag ── */
    if (pressed && g_resize_win) {
        int dx = x - g_resize_sx, dy = y - g_resize_sy;
        int nx = g_resize_swx, ny = g_resize_swy;
        int nw = g_resize_sww, nh = g_resize_swh;
        if (g_resize_edge & 2) nw = g_resize_sww + dx;
        if (g_resize_edge & 1) { nx = g_resize_swx + dx; nw = g_resize_sww - dx; }
        if (g_resize_edge & 8) nh = g_resize_swh + dy;
        if (g_resize_edge & 4) { ny = g_resize_swy + dy; nh = g_resize_swh - dy; }
        if (nw < WM_MIN_W) { if (g_resize_edge&1) nx = g_resize_swx+g_resize_sww-WM_MIN_W; nw=WM_MIN_W; }
        if (nh < WM_MIN_H) { if (g_resize_edge&4) ny = g_resize_swy+g_resize_swh-WM_MIN_H; nh=WM_MIN_H; }
        wm_window_t *rw = g_resize_win;
        wm_move(rw, nx, ny);
        wm_resize(rw, nw, nh);
        wm_draw_titlebar(rw);
        if (rw->on_resize) rw->on_resize(rw->userdata);
        return;
    }

    /* ── Move drag ── */
    if (pressed && g_drag_win) {
        int new_x = x - g_drag_win->drag_ox;
        int new_y = y - g_drag_win->drag_oy;
        wm_move(g_drag_win, new_x, new_y);
        return;
    }

    /* ── Button down ── */
    if (pressed && !was_down) {
        wm_window_t *hit = wm_hit(x, y);
        if (!hit) return;
        wm_raise(hit);

        /* Check resize edge first */
        int edge = wm_get_resize_edge(hit, x, y);
        /* Suppress resize if in title bar button zone (left buttons area) */
        int in_tb = !(hit->flags & WM_FLAG_NO_TITLEBAR) &&
                    (y >= hit->y && y < hit->y + WM_TITLEBAR_H);
        if (edge && !(in_tb && (edge & 4) && x < hit->x + BTN_MAX_LX + BTN_R + 4)) {
            g_resize_win  = hit;
            g_resize_edge = edge;
            g_resize_sx   = x; g_resize_sy = y;
            g_resize_swx  = hit->x; g_resize_swy = hit->y;
            g_resize_sww  = hit->w; g_resize_swh = hit->h;
            return;
        }

        if (in_tb) {
            int cy = hit->y + WM_TITLEBAR_H / 2;
            /* Close */
            { int dx=x-(hit->x+BTN_CLOSE_LX), dy2=y-cy;
              if(dx*dx+dy2*dy2 <= BTN_R*BTN_R){ wm_close(hit); return; } }
            /* Minimize */
            { int dx=x-(hit->x+BTN_MIN_LX),   dy2=y-cy;
              if(dx*dx+dy2*dy2 <= BTN_R*BTN_R){ wm_minimize(hit); return; } }
            /* Maximize / restore */
            { int dx=x-(hit->x+BTN_MAX_LX),   dy2=y-cy;
              if(dx*dx+dy2*dy2 <= BTN_R*BTN_R){
                  if(hit->maximized){ wm_restore(hit); }
                  else              { wm_maximize(hit); }
                  wm_draw_titlebar(hit);
                  if(hit->on_resize) hit->on_resize(hit->userdata);
                  return;
              } }
            /* Title bar drag */
            g_drag_win       = hit;
            hit->drag_active = 1;
            hit->drag_ox     = x - hit->x;
            hit->drag_oy     = y - hit->y;
        } else if (hit->on_click) {
            hit->on_click(hit->userdata, x, y, 1);
        }
    }

    /* ── Hover ── */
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

wm_window_t *wm_get_top(void) {
    /* g_windows is ordered lowest-z first; topmost = highest index */
    for (int i = g_win_count - 1; i >= 0; i--) {
        if (g_windows[i] && g_windows[i]->visible && !g_windows[i]->minimized)
            return g_windows[i];
    }
    return (void*)0;
}

wm_window_t **wm_get_all(int *count_out)
{
    if (count_out) *count_out = g_win_count;
    return g_windows;
}