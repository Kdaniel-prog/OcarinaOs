/*
 * event.h — OcarinaOs GUI Event System  (Phase 14)
 *
 * Lightweight event queue for the GUI toolkit.
 * The desktop event loop pushes events; widgets consume them.
 */
#pragma once
#include <stdint.h>

/* ── Event types ─────────────────────────────────────────────────────────── */
#define EVT_NONE          0
#define EVT_MOUSE_MOVE    1
#define EVT_MOUSE_DOWN    2
#define EVT_MOUSE_UP      3
#define EVT_KEY_DOWN      4
#define EVT_KEY_UP        5
#define EVT_PAINT         6   /* widget should redraw itself                 */
#define EVT_FOCUS_IN      7
#define EVT_FOCUS_OUT     8

/* ── Mouse buttons ───────────────────────────────────────────────────────── */
#define MOUSE_BTN_LEFT    1
#define MOUSE_BTN_RIGHT   2
#define MOUSE_BTN_MIDDLE  4

/* ── Event struct ────────────────────────────────────────────────────────── */
typedef struct {
    int      type;       /* EVT_*                                            */
    int      mx, my;     /* mouse position (screen coords)                   */
    uint8_t  buttons;    /* bitmask: MOUSE_BTN_*                             */
    int      key;        /* key code (kbd_poll() result) for KEY events      */
} gui_event_t;

/* ── Event queue ─────────────────────────────────────────────────────────── */
#define GUI_EVENT_QUEUE_SIZE  64

void         gui_event_init  (void);
void         gui_event_push  (gui_event_t e);
int          gui_event_pop   (gui_event_t *out);   /* returns 1 if got event */
int          gui_event_pending(void);
