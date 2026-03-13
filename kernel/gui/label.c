/*
 * label.c — OcarinaOs GUI Label Widget  (Phase 14)
 */
#include "label.h"
#include "canvas.h"

static int lbl_slen(const char *s) { int n=0; while(s[n]) n++; return n; }
static void lbl_strcpy(char *d, const char *s, int max) {
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]='\0';
}

static void label_draw(widget_t *self) {
    label_t  *l = (label_t *)self;
    if (!l->base.canvas) return;
    canvas_t *c = l->base.canvas;
    int x = l->base.x, y = l->base.y;
    int w = l->base.w, h = l->base.h;

    canvas_fill_rect(c, x, y, w, h, l->bg);

    int tw = lbl_slen(l->text) * 9;
    int tx;
    if (l->align == LABEL_ALIGN_CENTER) tx = x + (w - tw) / 2;
    else if (l->align == LABEL_ALIGN_RIGHT) tx = x + w - tw - 2;
    else tx = x + 2;

    int ty = y + (h - 8) / 2;
    canvas_put_str(c, tx, ty, l->text, l->fg, l->bg);
}

void label_init(label_t *l, int x, int y, int w, int h,
                const char *text, uint32_t fg, uint32_t bg) {
    widget_init(&l->base, WIDGET_LABEL, x, y, w, h);
    lbl_strcpy(l->text, text, (int)sizeof(l->text));
    l->fg    = fg;
    l->bg    = bg;
    l->align = LABEL_ALIGN_LEFT;
    l->base.draw = label_draw;
}

void label_set_text(label_t *l, const char *text) {
    lbl_strcpy(l->text, text, (int)sizeof(l->text));
    l->base.dirty = 1;
    label_draw(&l->base);
}
