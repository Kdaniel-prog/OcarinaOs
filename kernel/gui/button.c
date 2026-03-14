/*
 * button.c — OcarinaOs GUI Button Widget
 *
 * Rewritten to match widget.h (P4):
 *  - widget_t has no canvas/enabled/draw fields.
 *  - Draw writes to fb directly (gfx/fb HAL); widget_mark_dirty() flags surface.
 *  - on_event signature: (widget_t *self, int event, int ex, int ey)
 *  - widget_init() removed; base fields set directly in button_init().
 *  - gui_event_t removed; WIDGET_EVT_* integer codes used instead.
 */
#include "button.h"
#include "compositor.h"
#include "../../hal/fb.h"
#include "../../hal/gfx.h"
#include <stdint.h>
#include <stddef.h>

/* ── Colours ─────────────────────────────────────────────────────────────── */
#define BTN_COL_BG         0x0F1923
#define BTN_COL_BG_HOVER   0x162435
#define BTN_COL_BG_PRESS   0x0A1018
#define BTN_COL_BG_DIS     0x0A0F15
#define BTN_COL_BORDER     0x1E3248
#define BTN_COL_BORDER_HV  0x2E4A6A
#define BTN_COL_SHINE      0x1E3A5A
#define BTN_COL_FG         0x7AADCC
#define BTN_COL_FG_DIS     0x3A5A72

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static int btn_slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

static void btn_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (i < max - 1 && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

/* ── Draw ────────────────────────────────────────────────────────────────── */
static void button_draw(widget_t *self) {
    button_t *b = (button_t *)self;
    int x = b->base.x, y = b->base.y;
    int w = b->base.w, h = b->base.h;
    int enabled = !b->disabled;

    uint32_t bg, border;
    if (!enabled) {
        bg = BTN_COL_BG_DIS; border = BTN_COL_BORDER;
    } else if (b->state == BTN_STATE_PRESSED) {
        bg = BTN_COL_BG_PRESS; border = BTN_COL_BORDER_HV;
    } else if (b->state == BTN_STATE_HOVER) {
        bg = BTN_COL_BG_HOVER; border = BTN_COL_BORDER_HV;
    } else {
        bg = BTN_COL_BG; border = BTN_COL_BORDER;
    }

    gfx_fill_rect(x, y, w, h, bg);
    gfx_draw_rect(x, y, w, h, border);

    /* Top highlight shine */
    if (enabled && b->state != BTN_STATE_PRESSED)
        gfx_fill_rect(x + 1, y + 1, w - 2, 1, BTN_COL_SHINE);

    /* Label — centred */
    uint32_t fg = enabled ? BTN_COL_FG : BTN_COL_FG_DIS;
    int tw = btn_slen(b->text) * 9;
    int tx = x + (w - tw) / 2;
    int ty = y + (h - 8) / 2;
    if (b->state == BTN_STATE_PRESSED) { tx++; ty++; }
    fb_draw_str_at(tx, ty, b->text, fg, bg);

    widget_mark_dirty(self);
}

/* ── Event handler ───────────────────────────────────────────────────────── */
static void button_on_event(widget_t *self, int event, int ex, int ey) {
    button_t *b = (button_t *)self;
    int inside = (ex >= b->base.x && ex < b->base.x + b->base.w &&
                  ey >= b->base.y && ey < b->base.y + b->base.h);
    int changed = 0;

    switch (event) {
        case WIDGET_EVT_HOVER: {
            btn_state_t new_state = inside ? BTN_STATE_HOVER : BTN_STATE_NORMAL;
            if (b->state == BTN_STATE_PRESSED) new_state = BTN_STATE_PRESSED;
            if (new_state != b->state) { b->state = new_state; changed = 1; }
            break;
        }
        case WIDGET_EVT_CLICK:
            if (inside && !b->disabled) {
                b->state = BTN_STATE_PRESSED;
                button_draw(self);
                b->state = BTN_STATE_HOVER; changed = 1;
                if (b->onclick) b->onclick(b->userdata);
            }
            break;
        case WIDGET_EVT_FOCUS:
            b->base.focused = 1; changed = 1;
            break;
        case WIDGET_EVT_BLUR:
            b->base.focused = 0;
            b->state = BTN_STATE_NORMAL; changed = 1;
            break;
        default: break;
    }

    if (changed) button_draw(self);
}

/* ── Init ────────────────────────────────────────────────────────────────── */
void button_init(button_t *b,
                 int x, int y, int w, int h,
                 const char *text,
                 void (*onclick)(void *ud), void *ud) {
    /* Zero the whole struct */
    uint8_t *p = (uint8_t *)b;
    for (int i = 0; i < (int)sizeof(button_t); i++) p[i] = 0;

    b->base.type     = WIDGET_BUTTON;
    b->base.x = x;  b->base.y = y;
    b->base.w = w;  b->base.h = h;
    b->base.on_draw  = button_draw;
    b->base.on_event = button_on_event;
    b->base.surface  = NULL;   /* caller may attach a compositor surface */

    btn_strcpy(b->text, text, (int)sizeof(b->text));
    b->state    = BTN_STATE_NORMAL;
    b->disabled = 0;
    b->onclick  = onclick;
    b->userdata = ud;
}