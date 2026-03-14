/*
 * label.c — OcarinaOs GUI Label Widget
 *
 * Updated to match widget.h (P4):
 *  - canvas/widget_init/base.draw/base.dirty removed
 *  - draws via gfx/fb HAL directly, flags surface dirty via widget_mark_dirty()
 *  - base.on_draw replaces base.draw
 */
#include "label.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"

static int lbl_slen(const char *s) { int n=0; while(s[n]) n++; return n; }
static void lbl_strcpy(char *d, const char *s, int max) {
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]='\0';
}

static void label_draw(widget_t *self) {
    label_t *l = (label_t *)self;
    int x = l->base.x, y = l->base.y;
    int w = l->base.w, h = l->base.h;

    gfx_fill_rect(x, y, w, h, l->bg);

    int tw = lbl_slen(l->text) * 9;
    int tx;
    if      (l->align == LABEL_ALIGN_CENTER) tx = x + (w - tw) / 2;
    else if (l->align == LABEL_ALIGN_RIGHT)  tx = x + w - tw - 2;
    else                                     tx = x + 2;

    int ty = y + (h - 8) / 2;
    fb_draw_str_at(tx, ty, l->text, l->fg, l->bg);

    widget_mark_dirty(self);
}

void label_init(label_t *l, int x, int y, int w, int h,
                const char *text, uint32_t fg, uint32_t bg) {
    /* Zero the struct */
    uint8_t *p = (uint8_t *)l;
    for (int i = 0; i < (int)sizeof(label_t); i++) p[i] = 0;

    l->base.type    = WIDGET_LABEL;
    l->base.x = x;  l->base.y = y;
    l->base.w = w;  l->base.h = h;
    l->base.on_draw = label_draw;
    l->base.surface = (void*)0;

    lbl_strcpy(l->text, text, (int)sizeof(l->text));
    l->fg    = fg;
    l->bg    = bg;
    l->align = LABEL_ALIGN_LEFT;
}

void label_set_text(label_t *l, const char *text) {
    lbl_strcpy(l->text, text, (int)sizeof(l->text));
    label_draw(&l->base);   /* widget_mark_dirty called inside label_draw */
}