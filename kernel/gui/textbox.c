/*
 * textbox.c — OcarinaOs GUI Single-line Text Input  (Phase 14)
 */
#include "textbox.h"
#include "canvas.h"

static int tb_slen(const char *s){ int n=0; while(s[n]) n++; return n; }
static void tb_strcpy(char *d, const char *s, int max) {
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]='\0';
}

/* ── Draw ────────────────────────────────────────────────────────────────── */
static void textbox_draw(widget_t *self) {
    textbox_t *t = (textbox_t *)self;
    if (!t->base.canvas) return;
    canvas_t *c = t->base.canvas;

    int x = t->base.x, y = t->base.y;
    int w = t->base.w, h = t->base.h;
    int focused = t->base.focused;

    uint32_t bg     = focused ? TEXTBOX_COL_BG_FOCUS : TEXTBOX_COL_BG;
    uint32_t border = focused ? TEXTBOX_COL_BORDER_F : TEXTBOX_COL_BORDER;

    canvas_fill_rect(c, x, y, w, h, bg);
    canvas_draw_rect(c, x, y, w, h, border);

    /* Text area: 4px padding left/right */
    int tx = x + 4;
    int ty = y + (h - 8) / 2;
    int visible_chars = (w - 8) / 9;

    if (t->len == 0 && !focused) {
        /* Placeholder */
        canvas_put_str(c, tx, ty, t->placeholder, TEXTBOX_COL_PH, bg);
    } else {
        /* Render from scroll offset */
        int end = t->scroll + visible_chars;
        if (end > t->len) end = t->len;
        for (int i = t->scroll; i < end; i++) {
            char ch[2] = { t->buf[i], 0 };
            canvas_put_str(c, tx + (i - t->scroll) * 9, ty, ch,
                           TEXTBOX_COL_FG, bg);
        }
        /* Cursor */
        if (focused) {
            int cx = tx + (t->cursor - t->scroll) * 9;
            if (cx >= tx && cx < tx + w - 8)
                canvas_vline(c, cx, y + 3, h - 6, TEXTBOX_COL_CURSOR);
        }
    }
}

/* ── Event ───────────────────────────────────────────────────────────────── */
static void textbox_event(widget_t *self, gui_event_t *e) {
    textbox_t *t = (textbox_t *)self;
    int changed  = 0;

    if (e->type == EVT_MOUSE_DOWN) {
        int inside = (e->mx >= t->base.x && e->mx < t->base.x + t->base.w &&
                      e->my >= t->base.y && e->my < t->base.y + t->base.h);
        if (inside && !t->base.focused) {
            t->base.focused = 1; changed = 1;
        } else if (!inside && t->base.focused) {
            t->base.focused = 0; changed = 1;
        }
    }

    if (e->type == EVT_KEY_DOWN && t->base.focused) {
        char k = (char)e->key;

        if (k == '\b') {                        /* Backspace */
            if (t->cursor > 0) {
                for (int i = t->cursor - 1; i < t->len - 1; i++)
                    t->buf[i] = t->buf[i + 1];
                t->buf[--t->len] = '\0';
                t->cursor--;
                if (t->cursor < t->scroll) t->scroll = t->cursor;
                changed = 1;
            }
        } else if (k == '\r' || k == '\n') {    /* Enter — no-op for textbox */
            /* parent widget can check textbox_get() on ENTER event */
        } else if ((unsigned char)k >= 0x20 && (unsigned char)k < 0x7F) {
            if (t->len < TEXTBOX_MAX - 1) {
                for (int i = t->len; i > t->cursor; i--)
                    t->buf[i] = t->buf[i-1];
                t->buf[t->cursor++] = k;
                t->buf[++t->len]    = '\0';
                /* Scroll right if cursor out of view */
                int vw = (t->base.w - 8) / 9;
                if (t->cursor - t->scroll >= vw) t->scroll++;
                changed = 1;
            }
        }
    }

    if (changed) { t->base.dirty = 1; textbox_draw(self); }
}

/* ── Init ────────────────────────────────────────────────────────────────── */
void textbox_init(textbox_t *t, int x, int y, int w, int h,
                  const char *placeholder) {
    widget_init(&t->base, WIDGET_TEXTBOX, x, y, w, h);
    t->buf[0]  = '\0';
    t->len     = 0;
    t->cursor  = 0;
    t->scroll  = 0;
    tb_strcpy(t->placeholder, placeholder, (int)sizeof(t->placeholder));
    t->base.draw     = textbox_draw;
    t->base.on_event = textbox_event;
}

const char *textbox_get(textbox_t *t)  { return t->buf; }
void textbox_clear(textbox_t *t) {
    t->buf[0]='\0'; t->len=0; t->cursor=0; t->scroll=0;
    t->base.dirty=1; textbox_draw(&t->base);
}
void textbox_set(textbox_t *t, const char *text) {
    tb_strcpy(t->buf, text, TEXTBOX_MAX);
    t->len    = tb_slen(t->buf);
    t->cursor = t->len;
    t->scroll = 0;
    t->base.dirty=1; textbox_draw(&t->base);
}
