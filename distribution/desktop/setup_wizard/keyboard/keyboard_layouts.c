/* distribution/desktop/setup_wizard/keyboard/keyboard_layouts.c — the shipped keyboard layouts, read from the layout table (docs/desktop/compositor.md#keyboard-layouts). */
#include "keyboard_layouts.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LAYOUT_LIMIT  64
#define LINE_CAPACITY 192

static setup_keyboard_layout_t layouts[LAYOUT_LIMIT];
static int layout_count = -1;
static int sorted[LAYOUT_LIMIT];   /* layout indexes by name, for the binary search */

static int name_compare(const void *first, const void *second) {
    return strcmp(layouts[*(const int *)first].name, layouts[*(const int *)second].name);
}

/* "<name>|<title>|<letters>"; returns 0 when the line is a comment or malformed. */
static int line_parse(char *line, setup_keyboard_layout_t *layout) {
    line[strcspn(line, "\r\n")] = 0;
    if (line[0] == '#' || !line[0]) return 0;
    char *cursor = line, *name = strsep(&cursor, "|"), *title = strsep(&cursor, "|");
    if (!title || !name[0]) return 0;
    snprintf(layout->name, sizeof(layout->name), "%s", name);
    snprintf(layout->title, sizeof(layout->title), "%s", title);
    snprintf(layout->letters, sizeof(layout->letters), "%s", cursor ? cursor : "");
    return 1;
}

int setup_keyboard_layouts_load(void) {
    if (layout_count >= 0) return layout_count;
    layout_count = 0;
    FILE *file = fopen(SETUP_KEYBOARD_LAYOUTS_PATH, "re");
    if (!file) return 0;
    char line[LINE_CAPACITY];
    while (layout_count < LAYOUT_LIMIT && fgets(line, sizeof(line), file))
        if (line_parse(line, &layouts[layout_count])) { sorted[layout_count] = layout_count; layout_count++; }
    fclose(file);
    qsort(sorted, (size_t)layout_count, sizeof(sorted[0]), name_compare);
    return layout_count;
}

const setup_keyboard_layout_t *setup_keyboard_layout_at(int index) {
    return &layouts[index];
}

int setup_keyboard_layout_find(const char *name) {
    int low = 0, high = setup_keyboard_layouts_load() - 1;
    while (low <= high) {
        int middle = (low + high) / 2, order = strcmp(layouts[sorted[middle]].name, name);
        if (!order) return sorted[middle];
        if (order < 0) low = middle + 1;
        else high = middle - 1;
    }
    return -1;
}

const char *setup_keyboard_layout_title(const char *name) {
    int index = setup_keyboard_layout_find(name);
    return index < 0 ? name : layouts[index].title;
}
