/* distribution/desktop/settings/pages/time_language/time_language.c — Time & language: the clock, the date format and the keyboard layouts. */
#include "settings/settings.h"
#include "clock_format/clock_format.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define DROPDOWN_HEIGHT 36.0f

static toolkit_rectangle_t control_middle(const toolkit_rectangle_t *control, float height) {
    return (toolkit_rectangle_t){ control->x, control->y + (control->height - height) / 2, control->width, height };
}

/* "layout=hu,us" and "variant=,intl" from the two choices; the compositor switches as soon as the file changes. */
static void layouts_save(settings_t *settings) {
    char layouts[128], variants[128];
    int length_layouts = 0, length_variants = 0;
    int chosen[2] = { settings->layout, settings->second_layout - 1 };
    for (int slot = 0; slot < 2; slot++) {
        if (chosen[slot] < 0 || (slot == 1 && chosen[1] == chosen[0])) continue;
        const char *name = settings->layouts[chosen[slot]].name, *dash = strchr(name, '-');
        int layout_length = dash ? (int)(dash - name) : (int)strlen(name);
        length_layouts += snprintf(layouts + length_layouts, sizeof(layouts) - (size_t)length_layouts, "%s%.*s", slot ? "," : "", layout_length, name);
        length_variants += snprintf(variants + length_variants, sizeof(variants) - (size_t)length_variants, "%s%s", slot ? "," : "", dash ? dash + 1 : "");
    }
    if (settings_save(settings, KEYBOARD_FILE, "layout", layouts) == 0) settings_save(settings, KEYBOARD_FILE, "variant", variants);
}

static void clock_rows_draw(page_t *page) {
    settings_t *settings = page->settings;
    static toolkit_option_t formats[DATE_FORMAT_COUNT];
    static char examples[DATE_FORMAT_COUNT][32];
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    for (int index = 0; index < DATE_FORMAT_COUNT; index++) {
        clock_format_t format = { 1, "" };
        snprintf(format.date_format, sizeof(format.date_format), "%s", settings_date_formats[index]);
        clock_format_date(&format, &local, examples[index], sizeof(examples[index]));
        formats[index] = (toolkit_option_t){ examples[index], NULL };
    }
    page_section(page, "Date and time");
    toolkit_rectangle_t control = page_row(page, "ic_fluent_clock_20_regular", "24-hour clock", "Shows 14:30 instead of 2:30 PM in the taskbar and in File Explorer");
    if (toolkit_toggle(page->canvas, &(toolkit_toggle_t){ control_middle(&control, DROPDOWN_HEIGHT), &settings->clock_24_hour, 0 }))
        settings_save(settings, CLOCK_FILE, "clock_24_hour", settings->clock_24_hour ? "1" : "0");
    control = page_row(page, "ic_fluent_globe_20_regular", "Date format", "How dates are written in the taskbar and in File Explorer");
    int before = settings->date_format;
    toolkit_dropdown(page->canvas, &(toolkit_dropdown_t){ control_middle(&control, DROPDOWN_HEIGHT), formats, DATE_FORMAT_COUNT, &settings->date_format });
    if (settings->date_format != before) settings_save(settings, CLOCK_FILE, "date_format", settings_date_formats[settings->date_format]);
}

void time_language_page_draw(page_t *page) {
    settings_t *settings = page->settings;
    clock_rows_draw(page);
    page_section(page, "Keyboard");
    if (settings->layout_count == 0) { page_row(page, "ic_fluent_keyboard_20_regular", "Keyboard layouts", "The list of layouts is missing from this system"); return; }
    toolkit_rectangle_t control = page_row(page, "ic_fluent_keyboard_20_regular", "Keyboard layout", "The letters your keys type");
    int layout = settings->layout, second = settings->second_layout;
    toolkit_dropdown(page->canvas, &(toolkit_dropdown_t){ control_middle(&control, DROPDOWN_HEIGHT), settings->layout_options + 1, settings->layout_count, &settings->layout });
    control = page_row(page, "ic_fluent_keyboard_20_regular", "Second layout", "Switch between the two with the Windows key and Space");
    toolkit_dropdown(page->canvas, &(toolkit_dropdown_t){ control_middle(&control, DROPDOWN_HEIGHT), settings->layout_options, settings->layout_count + 1, &settings->second_layout });
    if (layout != settings->layout || second != settings->second_layout) layouts_save(settings);
}
