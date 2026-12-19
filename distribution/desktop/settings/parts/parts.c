/* distribution/desktop/settings/parts/parts.c — section titles, setting rows, saving and reading the settings files. */
#include "settings/settings.h"
#include "settings_file/settings_file.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECTION_HEIGHT   40.0f
#define ROW_HEIGHT       72.0f
#define ROW_GAP          4.0f
#define ROW_PADDING      22.0f
#define ROW_ICON_SIZE    24.0f
#define CONTROL_WIDTH    260.0f
#define SECTION_GAP      12.0f

const float settings_text_scales[TEXT_SIZE_COUNT] = { 1.0f, 1.25f, 1.5f };
const char *const settings_date_formats[DATE_FORMAT_COUNT] = { "iso", "year_first_dots", "day_first_dots", "day_first_slashes", "day_first_dashes", "month_first" };
const settings_voice_t settings_voices[VOICE_COUNT] = { { "Anna", "Female · calm", "f1" }, { "Berta", "Female · bright", "f5" }, { "Imre", "Male · deep", "m4" } };

void page_section(page_t *page, const char *title) {
    page->y += SECTION_GAP;
    toolkit_draw_text(page->canvas, &(toolkit_text_t){ title, page->x, page->y + (SECTION_HEIGHT - toolkit_text_line_height(page->canvas, SECTION_TITLE_SIZE)) / 2,
                                                       SECTION_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    page->y += SECTION_HEIGHT;
}

toolkit_rectangle_t page_row(page_t *page, const char *icon, const char *title, const char *detail) {
    toolkit_canvas_t *canvas = page->canvas;
    float control_width = page->width * 0.4f < CONTROL_WIDTH ? page->width * 0.4f : CONTROL_WIDTH;
    float text_x = page->x + ROW_PADDING + (icon ? ROW_ICON_SIZE + ROW_PADDING * 0.75f : 0), text_width = page->x + page->width - 2 * ROW_PADDING - control_width - text_x;
    toolkit_text_t detail_text = { detail, text_x, 0, ROW_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, text_width };
    float title_height = toolkit_text_line_height(canvas, ROW_TITLE_SIZE), detail_height = detail ? toolkit_text_height(canvas, &detail_text) : 0;
    float height = title_height + detail_height + 2 * ROW_PADDING * 0.75f;
    height = height < ROW_HEIGHT ? ROW_HEIGHT : height;
    toolkit_rectangle_t row = { page->x, page->y, page->width, height };
    toolkit_draw_box(canvas, &(toolkit_box_t){ row, CARD_RADIUS, CARD_FILL, NULL, 0, 0 });
    float centre = row.y + height / 2, text_y = centre - (title_height + detail_height) / 2;
    if (icon)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { page->x + ROW_PADDING, centre - ROW_ICON_SIZE / 2, ROW_ICON_SIZE, ROW_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_draw_text(canvas, &(toolkit_text_t){ title, text_x, text_y, ROW_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width });
    if (detail) { detail_text.y = text_y + title_height; toolkit_draw_text(canvas, &detail_text); }
    page->y += height + ROW_GAP;
    return (toolkit_rectangle_t){ row.x + row.width - ROW_PADDING - control_width, row.y, control_width, height };
}

int settings_save(settings_t *settings, const char *path, const char *key, const char *value) {
    if (settings_file_set(path, key, value) == 0) { settings->status[0] = 0; return 0; }
    snprintf(settings->status, sizeof(settings->status), "Could not save %s in %s: %s", key, path, strerror(errno));
    return -1;
}

void text_size_choice_draw(page_t *page, const toolkit_rectangle_t *area) {
    static const toolkit_segment_t segments[] = { { "Standard", NULL }, { "Large", NULL }, { "Extra large", NULL } };
    settings_t *settings = page->settings;
    if (!toolkit_segmented(page->canvas, &(toolkit_segmented_t){ *area, segments, 3, &settings->accessibility.scale, 1 })) return;
    char value[16];
    snprintf(value, sizeof(value), "%.2f", (double)settings_text_scales[settings->accessibility.scale]);
    settings_save(settings, ACCESSIBILITY_FILE, "text_scale", value);   /* every open program follows the file */
}

static int yes(const char *path, const char *key) {
    char value[16];
    return settings_file_get(path, key, value, sizeof(value)) == 0 && strcmp(value, "yes") == 0;
}

static void accessibility_load(settings_t *settings) {
    accessibility_choice_t *choice = &settings->accessibility;
    char value[32];
    float scale = settings_file_get(ACCESSIBILITY_FILE, "text_scale", value, sizeof(value)) == 0 ? strtof(value, NULL) : 1.25f;
    choice->scale = scale < 1.1f ? 0 : scale < 1.4f ? 1 : 2;
    choice->high_contrast = yes(ACCESSIBILITY_FILE, "high_contrast");
    choice->reduce_motion = yes(ACCESSIBILITY_FILE, "reduce_motion");
    choice->read_aloud = yes(ACCESSIBILITY_FILE, "read_aloud");
    choice->speed = settings_file_get(ACCESSIBILITY_FILE, "speech_speed", value, sizeof(value)) == 0 ? strtof(value, NULL) : 1.0f;
    choice->voice = 0;
    if (settings_file_get(ACCESSIBILITY_FILE, "voice", value, sizeof(value)) == 0)
        for (int index = 0; index < VOICE_COUNT; index++)
            if (strcmp(value, settings_voices[index].variant) == 0) choice->voice = index;
}

static void clock_load(settings_t *settings) {
    char value[32];
    settings->clock_24_hour = settings_file_get(CLOCK_FILE, "clock_24_hour", value, sizeof(value)) < 0 || value[0] != '0';
    settings->date_format = 0;
    if (settings_file_get(CLOCK_FILE, "date_format", value, sizeof(value)) == 0)
        for (int index = 0; index < DATE_FORMAT_COUNT; index++)
            if (strcmp(value, settings_date_formats[index]) == 0) settings->date_format = index;
}

/* The shipped layouts in table order; keyboard.conf names the first and second as "layout=hu,us" and "variant=,intl". */
static void layouts_load(settings_t *settings) {
    FILE *table = fopen(LAYOUT_TABLE, "re");
    char line[256], layouts[128] = "", variants[128] = "";
    settings->layout_count = 0;
    while (table && settings->layout_count < LAYOUT_LIMIT && fgets(line, sizeof(line), table)) {
        if (line[0] == '#' || !strchr(line, '|')) continue;
        keyboard_layout_t *layout = &settings->layouts[settings->layout_count++];
        char *cursor = line, *name = strsep(&cursor, "|"), *label = strsep(&cursor, "|");
        snprintf(layout->name, sizeof(layout->name), "%s", name);
        snprintf(layout->label, sizeof(layout->label), "%s", label ? label : name);
    }
    if (table) fclose(table);
    settings_file_get(KEYBOARD_FILE, "layout", layouts, sizeof(layouts));
    settings_file_get(KEYBOARD_FILE, "variant", variants, sizeof(variants));
    settings->layout = 0;
    settings->second_layout = 0;
    char *layout_cursor = layouts, *variant_cursor = variants;
    for (int slot = 0; slot < 2; slot++) {
        char *layout = strsep(&layout_cursor, ","), *variant = variant_cursor ? strsep(&variant_cursor, ",") : NULL, name[LAYOUT_NAME_CAPACITY * 2];
        if (!layout || !layout[0]) break;
        snprintf(name, sizeof(name), variant && variant[0] ? "%s-%s" : "%s", layout, variant);
        for (int index = 0; index < settings->layout_count; index++)
            if (strcmp(settings->layouts[index].name, name) == 0) { if (slot == 0) settings->layout = index; else settings->second_layout = index + 1; }
    }
    settings->layout_options[0] = (toolkit_option_t){ "None", NULL };
    for (int index = 0; index < settings->layout_count; index++) settings->layout_options[index + 1] = (toolkit_option_t){ settings->layouts[index].label, NULL };
}

void settings_load(settings_t *settings) {
    accessibility_load(settings);
    clock_load(settings);
    layouts_load(settings);
}
