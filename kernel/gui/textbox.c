/*
 * textbox.c — OcarinaOs GUI Single-line Text Input
 *
 * Updated to match widget.h (P4):
 *  - base.canvas / canvas_t removed; draws via gfx/fb HAL
 *  - gui_event_t * replaced with (int event, int ex, int ey) per widget_event_fn
 *  - widget_init() replaced with direct field assignment
 *  - base.draw  → base.on_draw
 *  - base.dirty → widget_mark_dirty()
 *
 * Key/focus routing: EVT_KEY_DOWN and EVT_FOCUS_IN/OUT map to WIDGET_EVT_*
 * from widget.h.  Mouse click focus uses WIDGET_EVT_CLICK with ex/ey.
 */
#include "textbox.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include <stdint.h>

static int tb_slen(const char *s) { int n=0; while(s[n]) n++; return n; }
static void tb_strcpy(char *d, const char *s, int max) {
    int i=0; while(i<max-1&&s[i]){d[i]=s[i];i++;} d[i]='\0';
}

/* ── Draw ────────────────────────────────────────────────────────────────── */
static void textbox_draw(widget_t *self) {
    textbox_t *t = (textbox_t *)self;
    int x = t->base.x, y = t->base.y;
    int w = t->base.w, h = t->base.h;
    int focused = t->base.focused;

    uint32_t bg     = focused ? TEXTBOX_COL_BG_FOCUS : TEXTBOX_COL_BG;
    uint32_t border = focused ? TEXTBOX_COL_BORDER_F : TEXTBOX_COL_BORDER;

    gfx_fill_rect(x, y, w, h, bg);
    gfx_draw_rect(x, y, w, h, border);

    int tx = x + 4;
    int ty = y + (h - 8) / 2;
    int visible_chars = (w - 8) / 9;

    if (t->len == 0 && !focused) {
        /* Placeholder */
        fb_draw_str_at(tx, ty, t->placeholder, TEXTBOX_COL_PH, bg);
    } else {
        /* Visible text from scroll offset */
        int end = t->scroll + visible_chars;
        if (end > t->len) end = t->len;
        for (int i = t->scroll; i < end; i++) {
            char ch[2] = { t->buf[i], '\0' };
            fb_draw_str_at(tx + (i - t->scroll) * 9, ty, ch,
                           TEXTBOX_COL_FG, bg);
        }
        /* Cursor */
        if (focused) {
            int cx = tx + (t->cursor - t->scroll) * 9;
            if (cx >= tx && cx < tx + w - 8)
                gfx_fill_rect(cx, y + 3, 1, h - 6, TEXTBOX_COL_CURSOR);
        }
    }

    widget_mark_dirty(self);
}

/* ── Event handler ───────────────────────────────────────────────────────── */
/*
 * widget_event_fn: (widget_t *self, int event, int ex, int ey)
 *
 * WIDGET_EVT_CLICK  — ex/ey = click position; gain/lose focus
 * WIDGET_EVT_FOCUS  — keyboard focus granted
 * WIDGET_EVT_BLUR   — keyboard focus lost
 * WIDGET_EVT_KEYDOWN — ex = key code (char), ey unused
 */
static void textbox_on_event(widget_t *self, int event, int ex, int ey) {
    textbox_t *t = (textbox_t *)self;
    int changed  = 0;

    switch (event) {
        case WIDGET_EVT_CLICK: {
            int inside = (ex >= t->base.x && ex < t->base.x + t->base.w &&
                          ey >= t->base.y && ey < t->base.y + t->base.h);
            if (inside && !t->base.focused) {
                t->base.focused = 1; changed = 1;
            } else if (!inside && t->base.focused) {
                t->base.focused = 0; changed = 1;
            }
            break;
        }
        case WIDGET_EVT_FOCUS:
            t->base.focused = 1; changed = 1;
            break;
        case WIDGET_EVT_BLUR:
            t->base.focused = 0; changed = 1;
            break;
        case WIDGET_EVT_KEYDOWN: {
            if (!t->base.focused) break;
            char k = (char)ex;   /* key code passed in ex */

            if (k == '\b') {
                if (t->cursor > 0) {
                    for (int i = t->cursor - 1; i < t->len - 1; i++)
                        t->buf[i] = t->buf[i + 1];
                    t->buf[--t->len] = '\0';
                    t->cursor--;
                    if (t->cursor < t->scroll) t->scroll = t->cursor;
                    changed = 1;
                }
            } else if (k == '\r' || k == '\n') {
                /* Enter: parent polls textbox_get() */
            } else if ((unsigned char)k >= 0x20 && (unsigned char)k < 0x7F) {
                if (t->len < TEXTBOX_MAX - 1) {
                    for (int i = t->len; i > t->cursor; i--)
                        t->buf[i] = t->buf[i - 1];
                    t->buf[t->cursor++] = k;
                    t->buf[++t->len]    = '\0';
                    int vw = (t->base.w - 8) / 9;
                    if (t->cursor - t->scroll >= vw) t->scroll++;
                    changed = 1;
                }
            }
            break;
        }
        default: break;
    }

    if (changed) textbox_draw(self);
}

/* ── Init ────────────────────────────────────────────────────────────────── */
void textbox_init(textbox_t *t, int x, int y, int w, int h,
                  const char *placeholder) {
    uint8_t *p = (uint8_t *)t;
    for (int i = 0; i < (int)sizeof(textbox_t); i++) p[i] = 0;

    t->base.type     = WIDGET_TEXTBOX;
    t->base.x = x;   t->base.y = y;
    t->base.w = w;   t->base.h = h;
    t->base.on_draw  = textbox_draw;
    t->base.on_event = textbox_on_event;
    t->base.surface  = (void*)0;

    t->buf[0] = '\0';
    t->len    = 0;
    t->cursor = 0;
    t->scroll = 0;
    tb_strcpy(t->placeholder, placeholder, (int)sizeof(t->placeholder));
}

const char *textbox_get(textbox_t *t) { return t->buf; }

void textbox_clear(textbox_t *t) {
    t->buf[0] = '\0'; t->len = 0; t->cursor = 0; t->scroll = 0;
    textbox_draw(&t->base);
}

void textbox_set(textbox_t *t, const char *text) {
    tb_strcpy(t->buf, text, TEXTBOX_MAX);
    t->len    = tb_slen(t->buf);
    t->cursor = t->len;
    t->scroll = 0;
    textbox_draw(&t->base);
}