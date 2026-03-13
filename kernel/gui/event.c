/*
 * event.c — OcarinaOs GUI Event Queue  (Phase 14)
 */
#include "event.h"

static gui_event_t eq_buf[GUI_EVENT_QUEUE_SIZE];
static int eq_head = 0;
static int eq_tail = 0;

void gui_event_init(void) {
    eq_head = 0;
    eq_tail = 0;
}

void gui_event_push(gui_event_t e) {
    int next = (eq_tail + 1) % GUI_EVENT_QUEUE_SIZE;
    if (next == eq_head) return;   /* queue full — drop oldest */
    eq_buf[eq_tail] = e;
    eq_tail = next;
}

int gui_event_pop(gui_event_t *out) {
    if (eq_head == eq_tail) return 0;
    *out   = eq_buf[eq_head];
    eq_head = (eq_head + 1) % GUI_EVENT_QUEUE_SIZE;
    return 1;
}

int gui_event_pending(void) {
    return eq_head != eq_tail;
}
