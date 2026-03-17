/*
 * kernel/wm/wm.h — OcarinaOs window manager  (P5 additions marked ★)
 *
 * Each window owns a surface_t.  The WM composites surfaces in z-order via
 * compositor_flush(); drag, resize, and minimize operate on surface
 * position/visibility rather than writing to the framebuffer directly.
 */

#ifndef WM_H
#define WM_H

#include "../gui/surface.h"
#include "../gui/compositor.h"
#include "ui_scale.h"
#include <stdint.h>

/* ── Window flags ────────────────────────────────────────────────────────── */
#define WM_FLAG_RESIZABLE    (1 << 0)
#define WM_FLAG_BORDERLESS   (1 << 1)
#define WM_FLAG_TOPMOST      (1 << 2)
#define WM_FLAG_NO_TITLEBAR  (1 << 3)

/* Title bar height — 32px at 720p baseline, scales with screen height */
#define WM_TITLEBAR_H  ui_dp(32)

/* ── Window struct ───────────────────────────────────────────────────────── */
typedef struct wm_window {
    int id;
    int x, y, w, h;
    int z;                         /* paint order                            */
    int visible;
    int minimized;
    int maximized;

    /* ★ P5: off-screen pixel buffer for this window's client area.
     *        Allocated by wm_open(), freed by wm_close(). */
    surface_t *surface;

    /* Title bar */
    char  title[64];
    uint32_t title_fg, title_bg;

    /* Drag state */
    int   drag_active;
    int   drag_ox, drag_oy;        /* cursor offset into title bar           */

    /* Saved geometry for restore-from-maximise */
    int   saved_x, saved_y, saved_w, saved_h;

    uint32_t flags;

    /* Intrusive linked list */
    struct wm_window *next;

    void *userdata;

    /* Optional per-window event callbacks (NULL = unused) */
    void (*on_click)(void *userdata, int x, int y, int btn);
    void (*on_hover)(void *userdata, int x, int y);
    void (*on_key)  (void *userdata, char c);
    void (*on_close)(void *userdata);          /* app cleanup before close  */
    void (*on_close_notify)(int window_id);    /* called by WM before free  */
    void (*on_resize)(void *userdata);         /* called after resize — app must redraw */
} wm_window_t;

/* ── Init ────────────────────────────────────────────────────────────────── */
void wm_init(void);

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

/*
 * wm_open — create a window, allocate its compositor surface, push onto
 * z-stack.  Returns the new window or NULL on error.
 */
wm_window_t *wm_open(const char *title,
                      int x, int y, int w, int h,
                      uint32_t flags);

/*
 * wm_close — hide, free surface, remove from stack.
 */
void wm_close(wm_window_t *win);

/* ── Compositing ─────────────────────────────────────────────────────────── */

/*
 * wm_redraw — signal that all visible windows need repainting.
 * Sets dirty=1 on every window surface; compositor_flush() will re-blit.
 *
 * For incremental updates (single window repaint) just set
 *   win->surface->dirty = 1
 * and call compositor_flush() at end of event loop.
 */
void wm_redraw(void);

/* ── Window operations ───────────────────────────────────────────────────── */

/* ★ P5: these manipulate surface->x/y/visible; no direct fb writes */
void wm_move   (wm_window_t *win, int new_x, int new_y);
void wm_resize (wm_window_t *win, int new_w, int new_h);
void wm_minimize(wm_window_t *win);
void wm_restore (wm_window_t *win);
void wm_maximize(wm_window_t *win);
void wm_raise   (wm_window_t *win);

/* ── Event / hit test ────────────────────────────────────────────────────── */

/*
 * wm_hit — return topmost visible window containing (x, y), or NULL.
 */
wm_window_t *wm_hit(int x, int y);

/*
 * wm_handle_mouse — process a mouse event (called from mouse IRQ callback
 * or main event loop).  Drives drag, resize, raise-on-click.
 */
void wm_handle_mouse(int x, int y, int buttons);

/*
 * wm_handle_click — alias registered with mouse_set_button_handler().
 * Fires only on button PRESS edge; 'pressed' is the newly-pressed bitmask.
 */
void wm_handle_click(int x, int y, uint8_t pressed);

/*
 * wm_handle_move — alias registered with mouse_set_move_handler().
 * Fires on every mouse packet; 'buttons' is the currently-held bitmask.
 */
void wm_handle_move(int x, int y, uint8_t buttons);

/*
 * wm_draw_titlebar — draw the title bar into the window's own surface.
 * Called automatically by wm_open(); call again after title changes.
 */
void wm_draw_titlebar(wm_window_t *win);

/* ── Accessors ───────────────────────────────────────────────────────────── */
int          wm_window_count(void);
wm_window_t *wm_get_top(void);   /* topmost visible window (keyboard focus) */
wm_window_t **wm_get_all(int *count_out); /* all windows, count in *count_out */

#endif /* WM_H */