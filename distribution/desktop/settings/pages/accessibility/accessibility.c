/* distribution/desktop/settings/pages/accessibility/accessibility.c — Accessibility: text size, high contrast, motion, and read aloud with its voice. */
#include "settings/settings.h"
#include <stdio.h>

#define CONTROL_HEIGHT   36.0f
#define VOICE_ROW_HEIGHT 52.0f
#define SPEED_MINIMUM    0.5f
#define SPEED_MAXIMUM    2.0f
#define SPEED_STEP       0.1f
#define VOICE_GROUP      2

static toolkit_rectangle_t control_middle(const toolkit_rectangle_t *control, float height) {
    return (toolkit_rectangle_t){ control->x, control->y + (control->height - height) / 2, control->width, height };
}

static void toggle_row(page_t *page, const char *const text[3], int *value, const char *key) {
    toolkit_rectangle_t control = page_row(page, text[0], text[1], text[2]);
    if (toolkit_toggle(page->canvas, &(toolkit_toggle_t){ control_middle(&control, CONTROL_HEIGHT), value, 0 }))
        settings_save(page->settings, ACCESSIBILITY_FILE, key, *value ? "yes" : "no");
}

static void voice_rows_draw(page_t *page) {
    settings_t *settings = page->settings;
    accessibility_choice_t *choice = &settings->accessibility;
    for (int index = 0; index < VOICE_COUNT; index++) {
        toolkit_rectangle_t area = { page->x, page->y, page->width, VOICE_ROW_HEIGHT };
        toolkit_next(page->canvas, &(toolkit_next_t){ .name = settings_voices[index].name });
        uint32_t state = toolkit_card(page->canvas, &(toolkit_card_t){ area, TOOLKIT_CARD_ROW, choice->voice == index, VOICE_GROUP, CARD_RADIUS, 0 });
        float centre = area.y + area.height / 2;
        toolkit_draw_radio(page->canvas, &(toolkit_mark_t){ { area.x + 22, centre - 10, 20, 20 }, choice->voice == index, 0 });
        toolkit_draw_text(page->canvas, &(toolkit_text_t){ settings_voices[index].name, area.x + 58, centre - toolkit_text_line_height(page->canvas, ROW_TITLE_SIZE) / 2,
                                                           ROW_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
        toolkit_text_t detail = { settings_voices[index].description, 0, centre - toolkit_text_line_height(page->canvas, ROW_DETAIL_SIZE) / 2, ROW_DETAIL_SIZE,
                                  TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
        detail.x = area.x + area.width - 22 - toolkit_text_width(page->canvas, &detail);
        toolkit_draw_text(page->canvas, &detail);
        page->y += VOICE_ROW_HEIGHT + 4;
        if (!(state & TOOLKIT_ACTIVATED) || choice->voice == index) continue;
        choice->voice = index;
        settings_save(settings, ACCESSIBILITY_FILE, "voice", settings_voices[index].variant);
    }
}

static void speed_row_draw(page_t *page) {
    settings_t *settings = page->settings;
    char detail[48];
    snprintf(detail, sizeof(detail), "%.1f\u00d7 the normal speed", (double)settings->accessibility.speed);
    toolkit_rectangle_t control = page_row(page, NULL, "Speed", detail);
    if (!toolkit_slider(page->canvas, &(toolkit_slider_t){ control, &settings->accessibility.speed, SPEED_MINIMUM, SPEED_MAXIMUM, SPEED_STEP })) return;
    char value[16];
    snprintf(value, sizeof(value), "%.1f", (double)settings->accessibility.speed);
    settings_save(settings, ACCESSIBILITY_FILE, "speech_speed", value);
}

void accessibility_page_draw(page_t *page) {
    settings_t *settings = page->settings;
    accessibility_choice_t *choice = &settings->accessibility;
    page_section(page, "Vision");
    toolkit_rectangle_t control = page_row(page, "ic_fluent_text_font_size_24_regular", "Text and icon size", "Makes text, icons, the taskbar and buttons bigger together");
    text_size_choice_draw(page, &(toolkit_rectangle_t){ control.x, control.y + (control.height - 40) / 2, control.width, 40 });
    toggle_row(page, (const char *const[3]){ "ic_fluent_accessibility_20_regular", "High-contrast theme", "Strong colours and thick outlines" }, &choice->high_contrast, "high_contrast");
    toggle_row(page, (const char *const[3]){ "ic_fluent_desktop_20_regular", "Reduce motion", "No window animations or fades" }, &choice->reduce_motion, "reduce_motion");
    page_section(page, "Hearing and speech");
    toggle_row(page, (const char *const[3]){ "ic_fluent_keyboard_20_regular", "Read aloud", "Reads the focused control with a natural voice; Ctrl+Alt+R turns it on or off" },
               &choice->read_aloud, "read_aloud");
    voice_rows_draw(page);
    speed_row_draw(page);
    control = page_row(page, NULL, "Test the voice", "Hello! This is how the chosen voice sounds.");
    char sample[64];
    snprintf(sample, sizeof(sample), "Hello! This is the voice of %s.", settings_voices[choice->voice].name);
    if (toolkit_button(page->canvas, &(toolkit_button_t){ control_middle(&control, CONTROL_HEIGHT), "Test voice", "ic_fluent_speaker_2_20_regular", TOOLKIT_BUTTON_ACCENT,
                                                          0, 0, 0, 1 }))
        toolkit_speak(settings->window, &(toolkit_speech_t){ sample, "en", settings_voices[choice->voice].variant });
}
