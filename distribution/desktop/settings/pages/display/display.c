/* distribution/desktop/settings/pages/display/display.c — System › Display: the size of everything, and what the screen shows. */
#include "settings/settings.h"
#include <stdio.h>

#define SCALE_CONTROL_HEIGHT 40.0f

void display_page_draw(page_t *page) {
    page_section(page, "Scale and layout");
    toolkit_rectangle_t control = page_row(page, "ic_fluent_text_font_size_24_regular", "Text and icon size",
                                           "Makes text, icons, the taskbar and buttons bigger together, in every program at once");
    text_size_choice_draw(page, &(toolkit_rectangle_t){ control.x, control.y + (control.height - SCALE_CONTROL_HEIGHT) / 2, control.width, SCALE_CONTROL_HEIGHT });
    float width, height, scale = settings_text_scales[page->settings->accessibility.scale];
    toolkit_screen_size(page->settings->window, &width, &height);   /* logical pixels at the window's scale */
    char detail[96];
    snprintf(detail, sizeof(detail), "%.0f \u00d7 %.0f pixels, chosen by the display driver", (double)(width * scale), (double)(height * scale));
    page_row(page, "ic_fluent_desktop_20_regular", "Screen", detail);
}
