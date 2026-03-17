/*
 * button.h — OcarinaOs GUI Button Widget
 */
#pragma once
#include "widget.h"
#include <stdint.h>

/* ── Button visual states ────────────────────────────────────────────────── */
typedef enum {
    BTN_STATE_NORMAL  = 0,
    BTN_STATE_HOVER   = 1,
    BTN_STATE_PRESSED = 2,
} btn_state_t;

/* ── Button widget ───────────────────────────────────────────────────────── */
typedef struct {
    widget_t  base;               /* must be first — cast-compatible */
    char      text[64];
    btn_state_t state;
    int       disabled;           /* replaces old base.enabled */
    void    (*onclick)(void *ud);
    void     *userdata;
} button_t;

/* ── API ─────────────────────────────────────────────────────────────────── */
void button_init(button_t *b,
                 int x, int y, int w, int h,
                 const char *text,
                 void (*onclick)(void *ud), void *ud);