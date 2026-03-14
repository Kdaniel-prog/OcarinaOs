/*
 * kernel/gui/widget.c — OcarinaOs widget toolkit  (P4)
 *
 * Provides the shared widget lifecycle.  Individual widget types (button,
 * label, textbox) implement their own on_draw() callbacks that write pixels
 * into widget->surface->pixels instead of the framebuffer.
 */

#include "widget.h"
#include "compositor.h"
#include "../../kernel/mm/heap.h"
#include "../../hal/serial.h"
#include <stddef.h>

widget_t *widget_create(widget_type_t type,
                        int x, int y, int w, int h,
                        int z,
                        uint32_t fg, uint32_t bg,
                        widget_draw_fn on_draw,
                        widget_event_fn on_event)
{
    widget_t *wg = (widget_t *)kmalloc(sizeof(widget_t));
    if (!wg) { serial_puts("[Widget] OOM\n"); return NULL; }

    wg->type     = type;
    wg->x = x; wg->y = y; wg->w = w; wg->h = h;
    wg->fg = fg; wg->bg = bg;
    wg->text     = NULL;
    wg->focused  = 0;
    wg->pressed  = 0;
    wg->on_draw  = on_draw;
    wg->on_event = on_event;
    wg->next     = NULL;
    wg->userdata = NULL;

    /* ★ P4: create compositor surface */
    wg->surface = compositor_create_surface(x, y, w, h, z);
    if (!wg->surface)
        serial_puts("[Widget] Warning: surface allocation failed.\n");

    return wg;
}

void widget_destroy(widget_t *wg)
{
    if (!wg) return;
    if (wg->surface) compositor_destroy_surface(wg->surface);
    kfree(wg);
}

void widget_redraw(widget_t *wg)
{
    if (!wg) return;
    if (wg->on_draw) wg->on_draw(wg);
    widget_mark_dirty(wg);
}

void widget_dispatch_event(widget_t *wg, int event, int ex, int ey)
{
    if (!wg || !wg->on_event) return;
    wg->on_event(wg, event, ex, ey);
}
