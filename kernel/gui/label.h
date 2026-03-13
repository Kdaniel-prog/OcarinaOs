/*
 * label.h — OcarinaOs GUI Label Widget  (Phase 14)
 */
#pragma once
#include "widget.h"

#define LABEL_ALIGN_LEFT   0
#define LABEL_ALIGN_CENTER 1
#define LABEL_ALIGN_RIGHT  2

typedef struct {
    widget_t base;
    char     text[128];
    uint32_t fg;
    uint32_t bg;
    int      align;
} label_t;

void label_init(label_t *l, int x, int y, int w, int h,
                const char *text, uint32_t fg, uint32_t bg);
void label_set_text(label_t *l, const char *text);
