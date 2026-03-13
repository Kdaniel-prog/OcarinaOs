/*
 * button.h — OcarinaOs GUI Button Widget  (Phase 14)
 */
#pragma once
#include "widget.h"

/* ── Colour scheme ───────────────────────────────────────────────────────── */
#define BTN_COL_BG        0x1A2535
#define BTN_COL_BG_HOVER  0x223044
#define BTN_COL_BG_PRESS  0x0F1A27
#define BTN_COL_BG_DIS    0x141820
#define BTN_COL_BORDER    0x2A4060
#define BTN_COL_BORDER_HV 0x3A6090
#define BTN_COL_FG        0xC8D8E8
#define BTN_COL_FG_DIS    0x445566
#define BTN_COL_SHINE     0x2A3D55  /* top highlight line */

/* ── Button states ───────────────────────────────────────────────────────── */
#define BTN_STATE_NORMAL  0
#define BTN_STATE_HOVER   1
#define BTN_STATE_PRESSED 2

/* ── Button struct ───────────────────────────────────────────────────────── */
typedef struct {
    widget_t  base;           /* MUST be first member */
    char      text[64];
    int       state;          /* BTN_STATE_*           */
    void    (*onclick)(void *userdata);
    void     *userdata;
} button_t;

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

/* Initialise a button_t in-place (no heap alloc).
 * Set canvas before calling widget_redraw(). */
void button_init(button_t *b,
                 int x, int y, int w, int h,
                 const char *text,
                 void (*onclick)(void *ud), void *ud);
