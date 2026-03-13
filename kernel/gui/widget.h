/*
 * widget.h — OcarinaOs GUI Widget Base  (Phase 14)
 *
 * All GUI widgets share this base struct.
 * Concrete widgets (button, label, textbox) embed it as their first member
 * so they can be cast to widget_t* freely (C "inheritance").
 */
#pragma once
#include "canvas.h"
#include "event.h"
#include <stdint.h>

/* ── Widget types ────────────────────────────────────────────────────────── */
#define WIDGET_UNKNOWN   0
#define WIDGET_LABEL     1
#define WIDGET_BUTTON    2
#define WIDGET_TEXTBOX   3
#define WIDGET_PANEL     4
#define WIDGET_LISTBOX   5

/* ── Base widget ─────────────────────────────────────────────────────────── */
typedef struct widget {
    int   type;          /* WIDGET_*                                         */
    int   x, y;          /* position relative to window client area          */
    int   w, h;          /* size in pixels                                   */
    int   visible;       /* 0 = hidden                                       */
    int   enabled;       /* 0 = greyed out, ignores events                   */
    int   focused;       /* 1 = has keyboard focus                           */
    int   dirty;         /* 1 = needs redraw                                 */

    /* Parent canvas — set by the window that owns this widget */
    canvas_t *canvas;

    /* Virtual dispatch */
    void (*draw)  (struct widget *self);
    void (*on_event)(struct widget *self, gui_event_t *e);
    void (*destroy)(struct widget *self);

    /* Linked list of siblings in the same window */
    struct widget *next;
} widget_t;

/* ── Widget helpers ──────────────────────────────────────────────────────── */

/* Initialise base fields to sane defaults */
void widget_init(widget_t *w, int type, int x, int y, int ww, int wh);

/* Dispatch an event to a widget (calls w->on_event if enabled+visible) */
void widget_dispatch(widget_t *w, gui_event_t *e);

/* Redraw a widget if dirty (calls w->draw) */
void widget_redraw(widget_t *w);

/* Hit-test: is (mx, my) inside widget? (widget-relative coordinates) */
static inline int widget_hit(widget_t *w, int mx, int my) {
    return mx >= w->x && mx < w->x + w->w &&
           my >= w->y && my < w->y + w->h;
}

/* ── Widget list (a window's child widgets) ──────────────────────────────── */

/* Send event to all widgets in list */
void widget_list_dispatch(widget_t *head, gui_event_t *e);

/* Redraw all dirty widgets in list */
void widget_list_redraw(widget_t *head);
