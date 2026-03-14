/*
 * kernel/gui/widget.h — OcarinaOs widget toolkit  (P4 additions marked ★)
 *
 * Drop-in replacement for your existing widget.h.
 * Changes vs P3: every widget carries a compositor_surface_t pointer so
 * on_draw() writes pixels into its own off-screen buffer instead of
 * directly into the framebuffer.
 */

#ifndef WIDGET_H
#define WIDGET_H

#include "compositor.h"
#include <stdint.h>

/* ── Widget type tags ────────────────────────────────────────────────────── */
typedef enum {
    WIDGET_BUTTON = 0,
    WIDGET_LABEL,
    WIDGET_TEXTBOX,
    WIDGET_PANEL,
    WIDGET_CUSTOM,
} widget_type_t;

/* ── Forward declaration ─────────────────────────────────────────────────── */
struct widget;
typedef struct widget widget_t;

/* ── Callbacks ───────────────────────────────────────────────────────────── */
typedef void (*widget_draw_fn)(widget_t *self);
typedef void (*widget_event_fn)(widget_t *self, int event, int ex, int ey);

/* ── Widget struct ───────────────────────────────────────────────────────── */
struct widget {
    widget_type_t       type;

    /* Screen position and size — mirrors surface->x/y/w/h when surface != NULL */
    int x, y, w, h;

    /* ★ P4: off-screen pixel buffer.  Allocated by widget_create() via
     *        compositor_create_surface().  NULL for non-visual widgets. */
    compositor_surface_t *surface;

    /* Visual state */
    uint32_t            fg, bg;
    const char         *text;
    int                 focused;
    int                 pressed;

    /* Callbacks */
    widget_draw_fn      on_draw;
    widget_event_fn     on_event;

    /* Intrusive linked list for child widgets */
    widget_t           *next;

    /* Arbitrary per-widget data */
    void               *userdata;
};

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

/*
 * widget_create — allocate a widget and (★ P4) create a compositor surface
 * for it.  z controls paint order.
 */
widget_t *widget_create(widget_type_t type,
                        int x, int y, int w, int h,
                        int z,
                        uint32_t fg, uint32_t bg,
                        widget_draw_fn on_draw,
                        widget_event_fn on_event);

void widget_destroy(widget_t *w);

/* ── ★ P4 helpers ────────────────────────────────────────────────────────── */

/*
 * widget_mark_dirty — set surface->dirty so compositor_flush() will re-blit
 * this widget on the next frame.  Call after any state change that affects
 * appearance (text change, hover, focus, etc.).
 */
static inline void widget_mark_dirty(widget_t *w)
{
    if (w && w->surface) compositor_mark_dirty(w->surface);
}

/*
 * widget_redraw — call on_draw(w) then widget_mark_dirty(w).
 * Use this whenever the widget's visual state changes.
 */
void widget_redraw(widget_t *w);

/* ── Event dispatch ──────────────────────────────────────────────────────── */
void widget_dispatch_event(widget_t *w, int event, int ex, int ey);

/* ── Event codes ─────────────────────────────────────────────────────────── */
#define WIDGET_EVT_CLICK    1
#define WIDGET_EVT_HOVER    2
#define WIDGET_EVT_KEYDOWN  3
#define WIDGET_EVT_FOCUS    4
#define WIDGET_EVT_BLUR     5

#endif /* WIDGET_H */
