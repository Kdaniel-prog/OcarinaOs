/* distribution/desktop/setup_wizard/parts.c — small pieces several setup pages draw: pills and hint lines (docs/design/mockups.css). */
#include "setup_wizard.h"
#include <stddef.h>

#define PILL_TEXT_SIZE   12.0f
#define PILL_PADDING_X   9.0f
#define PILL_PADDING_Y   3.0f
#define PILL_RADIUS      10.0f
#define HINT_TEXT_SIZE   12.8f
#define HINT_ICON_SIZE   16.0f
#define HINT_ICON_GAP    8.0f

typedef struct {
    toolkit_color_t fill, text;
} pill_colors_t;

static const pill_colors_t pill_colors[] = {
    [SETUP_PILL_ACCENT]   = { TOOLKIT_COLOR_ACCENT_TINT, 0xFFA8E2FFu },
    [SETUP_PILL_BUSINESS] = { 0x2EA078FFu, 0xFFC3A8FFu },   /* rgba(160, 120, 255, 0.18) */
};

float setup_pill_height(toolkit_canvas_t *canvas) {
    return toolkit_text_line_height(canvas, PILL_TEXT_SIZE) + 2 * PILL_PADDING_Y;
}

static toolkit_text_t pill_text(const char *text, float x, float y, toolkit_color_t color) {
    return (toolkit_text_t){ text, x + PILL_PADDING_X, y + PILL_PADDING_Y, PILL_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, color, 0 };
}

float setup_pill_width(toolkit_canvas_t *canvas, const char *text) {
    toolkit_text_t measured = pill_text(text, 0, 0, 0);
    return toolkit_text_width(canvas, &measured) + 2 * PILL_PADDING_X;
}

void setup_pill_draw(toolkit_canvas_t *canvas, const setup_pill_t *pill) {
    const pill_colors_t *colors = &pill_colors[pill->style];
    toolkit_draw_box(canvas, &(toolkit_box_t){ { pill->x, pill->y, setup_pill_width(canvas, pill->text), setup_pill_height(canvas) }, PILL_RADIUS, colors->fill,
                                               NULL, 0, 0 });
    toolkit_text_t text = pill_text(pill->text, pill->x, pill->y, colors->text);
    toolkit_draw_text(canvas, &text);
}

float setup_hint_draw(toolkit_canvas_t *canvas, const char *icon, const char *text, const toolkit_rectangle_t *area) {
    toolkit_text_t hint = { text, area->x + HINT_ICON_SIZE + HINT_ICON_GAP, area->y, HINT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY,
                            area->width - HINT_ICON_SIZE - HINT_ICON_GAP };
    float line = toolkit_text_line_height(canvas, HINT_TEXT_SIZE);
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { area->x, area->y + (line - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE, HINT_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    return toolkit_draw_text(canvas, &hint);
}
