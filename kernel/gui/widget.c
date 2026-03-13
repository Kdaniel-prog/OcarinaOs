/*
 * widget.c — OcarinaOs GUI Widget Base  (Phase 14)
 */
#include "widget.h"

void widget_init(widget_t *w, int type, int x, int y, int ww, int wh) {
    w->type    = type;
    w->x       = x;    w->y       = y;
    w->w       = ww;   w->h       = wh;
    w->visible = 1;
    w->enabled = 1;
    w->focused = 0;
    w->dirty   = 1;
    w->canvas  = (canvas_t *)0;
    w->draw    = (void *)0;
    w->on_event= (void *)0;
    w->destroy = (void *)0;
    w->next    = (widget_t *)0;
}

void widget_dispatch(widget_t *w, gui_event_t *e) {
    if (!w->visible || !w->enabled) return;
    if (w->on_event) w->on_event(w, e);
}

void widget_redraw(widget_t *w) {
    if (!w->visible || !w->dirty) return;
    if (w->draw) { w->draw(w); w->dirty = 0; }
}

void widget_list_dispatch(widget_t *head, gui_event_t *e) {
    for (widget_t *cur = head; cur; cur = cur->next)
        widget_dispatch(cur, e);
}

void widget_list_redraw(widget_t *head) {
    for (widget_t *cur = head; cur; cur = cur->next)
        widget_redraw(cur);
}
