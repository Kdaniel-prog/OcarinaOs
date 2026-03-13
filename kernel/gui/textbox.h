/*
 * textbox.h — OcarinaOs GUI Single-line Text Input  (Phase 14)
 */
#pragma once
#include "widget.h"

#define TEXTBOX_MAX  128

#define TEXTBOX_COL_BG        0x0D1520
#define TEXTBOX_COL_BG_FOCUS  0x111E30
#define TEXTBOX_COL_BORDER    0x2A4060
#define TEXTBOX_COL_BORDER_F  0x3A80C0
#define TEXTBOX_COL_FG        0xD0E8FF
#define TEXTBOX_COL_CURSOR    0x00D4FF
#define TEXTBOX_COL_PH        0x3A5070  /* placeholder text colour */

typedef struct {
    widget_t base;
    char     buf[TEXTBOX_MAX];
    int      len;
    int      cursor;          /* cursor position (0..len)        */
    int      scroll;          /* horizontal scroll offset chars  */
    char     placeholder[64];
} textbox_t;

void textbox_init(textbox_t *t, int x, int y, int w, int h,
                  const char *placeholder);

/* Get current text */
const char *textbox_get(textbox_t *t);

/* Set text programmatically */
void textbox_set(textbox_t *t, const char *text);

/* Clear */
void textbox_clear(textbox_t *t);
