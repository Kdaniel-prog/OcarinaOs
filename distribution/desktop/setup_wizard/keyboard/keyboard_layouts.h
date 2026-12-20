/* distribution/desktop/setup_wizard/keyboard/keyboard_layouts.h — the shipped keyboard layouts, read from the layout table (docs/desktop/compositor.md#keyboard-layouts). */
#pragma once
#include "answers.h"

#define SETUP_KEYBOARD_LAYOUTS_PATH "/usr/share/ocarina/keyboard-layouts.table"
#define SETUP_KEYBOARD_TITLE_CAPACITY 64
#define SETUP_KEYBOARD_LETTERS_CAPACITY 8

typedef struct {
    char name[SETUP_KEYBOARD_LAYOUT_CAPACITY];       /* "hu", "hu-101_qwerty_comma_dead": the layout and its variant */
    char title[SETUP_KEYBOARD_TITLE_CAPACITY];       /* "Hungarian (101 keys, QWERTY)" */
    char letters[SETUP_KEYBOARD_LETTERS_CAPACITY];   /* "QWERTZ", "AZERTY", or "" */
} setup_keyboard_layout_t;

/* Reads the table once; returns the number of layouts, 0 when the file is missing. */
int setup_keyboard_layouts_load(void);
const setup_keyboard_layout_t *setup_keyboard_layout_at(int index);
/* The index of the layout by its name (binary search over a sorted index), or -1. */
int setup_keyboard_layout_find(const char *name);
/* The layout's title, or its name when the table does not list it. */
const char *setup_keyboard_layout_title(const char *name);
