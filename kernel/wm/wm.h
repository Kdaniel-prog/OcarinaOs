#pragma once
#include <stdint.h>

/* ── Geometry ────────────────────────────────────────────────────────────── */
#define WM_MAX_WINDOWS  16
#define WM_TITLE_H      28          /* title bar height in pixels            */

/* ── Window state flags ──────────────────────────────────────────────────── */
#define WM_STATE_NORMAL    0
#define WM_STATE_MINIMIZED 1
#define WM_STATE_MAXIMIZED 2

/* ── Window struct ───────────────────────────────────────────────────────── */
typedef struct window {
    int      id;
    char     title[64];

    /* current on-screen geometry */
    int      x, y, w, h;

    /* saved geometry for restore-from-maximize */
    int      saved_x, saved_y, saved_w, saved_h;

    int      visible;   /* 0 = hidden / minimized */
    int      focused;
    int      state;     /* WM_STATE_* */

    /* Z-order: index in the global z_stack[] array (0 = bottom) */
    int      z;

    /* content callback – called after chrome is drawn */
    void   (*on_draw)(void *userdata);

    /* keyboard callback – called when this window has focus */
    void   (*on_key)(void *userdata, char c);

    void    *userdata;
} window_t;

/* ── Public API ──────────────────────────────────────────────────────────── */

/* Lifecycle */
void      wm_init      (void);
int       wm_open      (const char *title, int x, int y, int w, int h);
void      wm_close     (int id);

/* Redraw */
void      wm_redraw    (int id);
void      wm_redraw_all(void);

/* State changes */
void      wm_minimize  (int id);
void      wm_maximize  (int id);
void      wm_restore   (int id);

/* Z-order */
void      wm_raise     (int id);   /* bring to top of stack   */
void      wm_lower     (int id);   /* send to bottom of stack */

/* Input routing */
void      wm_handle_click(int mx, int my, uint8_t btn);
void      wm_handle_move (int mx, int my, uint8_t buttons);

/* Queries */
window_t *wm_get          (int id);
window_t *wm_get_by_index (int slot);  /* slot 0..WM_MAX_WINDOWS-1 */
int       wm_count        (void);
int       wm_focused_id   (void);      /* id of focused window, or -1 */