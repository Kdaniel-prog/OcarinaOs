/*
 * button.c — OcarinaOs GUI Button Widget  (Phase 14)
 */
#include "button.h"
#include "canvas.h"

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static int btn_slen(const char *s) { int n=0; while(s[n]) n++; return n; }

static void btn_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (i < max-1 && src[i]) { dst[i]=src[i]; i++; }
    dst[i] = '\0';
}

/* ── Draw ────────────────────────────────────────────────────────────────── */
static void button_draw(widget_t *self) {
    button_t *b = (button_t *)self;
    if (!b->base.canvas) return;

    canvas_t *c  = b->base.canvas;
    int x = b->base.x, y = b->base.y;
    int w = b->base.w, h = b->base.h;

    /* Background */
    uint32_t bg, border;
    if (!b->base.enabled) {
        bg = BTN_COL_BG_DIS; border = BTN_COL_BORDER;
    } else if (b->state == BTN_STATE_PRESSED) {
        bg = BTN_COL_BG_PRESS; border = BTN_COL_BORDER_HV;
    } else if (b->state == BTN_STATE_HOVER) {
        bg = BTN_COL_BG_HOVER; border = BTN_COL_BORDER_HV;
    } else {
        bg = BTN_COL_BG; border = BTN_COL_BORDER;
    }

    canvas_fill_rect(c, x, y, w, h, bg);
    canvas_draw_rect(c, x, y, w, h, border);

    /* Top highlight shine */
    if (b->base.enabled && b->state != BTN_STATE_PRESSED)
        canvas_hline(c, x+1, y+1, w-2, BTN_COL_SHINE);

    /* Label — centred */
    uint32_t fg = b->base.enabled ? BTN_COL_FG : BTN_COL_FG_DIS;
    int tw  = btn_slen(b->text) * 9;
    int tx  = x + (w - tw) / 2;
    int ty  = y + (h - 8) / 2;
    if (b->state == BTN_STATE_PRESSED) { tx++; ty++; }  /* press offset */
    canvas_put_str(c, tx, ty, b->text, fg, bg);
}

/* ── Event handler ───────────────────────────────────────────────────────── */
static void button_event(widget_t *self, gui_event_t *e) {
    button_t *b  = (button_t *)self;
    int inside   = (e->mx >= b->base.x && e->mx < b->base.x + b->base.w &&
                    e->my >= b->base.y && e->my < b->base.y + b->base.h);
    int changed  = 0;

    switch (e->type) {
        case EVT_MOUSE_MOVE: {
            int new_state = inside ? BTN_STATE_HOVER : BTN_STATE_NORMAL;
            if (b->state == BTN_STATE_PRESSED) new_state = BTN_STATE_PRESSED;
            if (new_state != b->state) { b->state = new_state; changed = 1; }
            break;
        }
        case EVT_MOUSE_DOWN:
            if (inside && (e->buttons & MOUSE_BTN_LEFT)) {
                b->state = BTN_STATE_PRESSED; changed = 1;
            }
            break;
        case EVT_MOUSE_UP:
            if (b->state == BTN_STATE_PRESSED) {
                b->state = inside ? BTN_STATE_HOVER : BTN_STATE_NORMAL;
                changed  = 1;
                if (inside && b->onclick)
                    b->onclick(b->userdata);
            }
            break;
        default: break;
    }

    if (changed) { b->base.dirty = 1; button_draw(self); }
}

/* ── Init ────────────────────────────────────────────────────────────────── */
void button_init(button_t *b,
                 int x, int y, int w, int h,
                 const char *text,
                 void (*onclick)(void *ud), void *ud) {
    widget_init(&b->base, WIDGET_BUTTON, x, y, w, h);
    btn_strcpy(b->text, text, (int)sizeof(b->text));
    b->state    = BTN_STATE_NORMAL;
    b->onclick  = onclick;
    b->userdata = ud;
    b->base.draw     = button_draw;
    b->base.on_event = button_event;
}
