/* distribution/desktop/setup_wizard/parts.c — small pieces several setup pages draw: pills, hint lines, sizes (docs/design/mockups.css). */
#include "setup_wizard.h"
#include <stdio.h>
#include <string.h>

#define PILL_TEXT_SIZE   12.0f
#define PILL_PADDING_X   9.0f
#define PILL_PADDING_Y   3.0f
#define PILL_RADIUS      10.0f
#define HINT_TEXT_SIZE   12.8f
#define HINT_ICON_SIZE   16.0f
#define HINT_ICON_GAP    8.0f
#define DOT_SIZE         5.0f            /* .personality::before: a 0.8em bullet */
#define DOT_GAP          6.0f
#define SIZE_UNIT        1000ull
#define LINE_CAPACITY    256
#define SCROLL_BAR_GAP   8.0f
#define SCROLL_BAR_WIDTH 4.0f
#define SCROLL_BAR_COLOR 0x808F8F8Fu   /* the tertiary text colour at half strength */
#define SIZE_ONE_DECIMAL 10              /* below ten units a size keeps one decimal: "2.1 GB", "12 GB" */

typedef struct {
    toolkit_color_t fill, text;
    int             dot;
} pill_colors_t;

static const pill_colors_t pill_colors[] = {
    [SETUP_PILL_ACCENT]   = { TOOLKIT_COLOR_ACCENT_TINT, 0xFFA8E2FFu, 0 },
    [SETUP_PILL_BUSINESS] = { 0x2EA078FFu, 0xFFC3A8FFu, 0 },   /* rgba(160, 120, 255, 0.18) */
    [SETUP_PILL_LINUX]    = { 0x24FFC400u, 0xFFFFD666u, 1 },   /* rgba(255, 196, 0, 0.14) */
    [SETUP_PILL_NATIVE]   = { 0x29A078FFu, 0xFFC3A8FFu, 1 },   /* rgba(160, 120, 255, 0.16) */
    [SETUP_PILL_QUIET]    = { 0x14FFFFFFu, TOOLKIT_COLOR_TEXT_SECONDARY, 0 },   /* .method-card.advanced .pill */
};

float setup_pill_height(toolkit_canvas_t *canvas) {
    return toolkit_text_line_height(canvas, PILL_TEXT_SIZE) + 2 * PILL_PADDING_Y;
}

static float pill_dot(const pill_colors_t *colors) {
    return colors->dot ? DOT_SIZE + DOT_GAP : 0;
}

static toolkit_text_t pill_text(const setup_pill_t *pill, const pill_colors_t *colors) {
    return (toolkit_text_t){ pill->text, pill->x + PILL_PADDING_X + pill_dot(colors), pill->y + PILL_PADDING_Y, PILL_TEXT_SIZE,
                             colors->dot ? TOOLKIT_WEIGHT_REGULAR : TOOLKIT_WEIGHT_SEMIBOLD, colors->text, 0 };
}

float setup_pill_width(toolkit_canvas_t *canvas, const setup_pill_t *pill) {
    const pill_colors_t *colors = &pill_colors[pill->style];
    toolkit_text_t measured = pill_text(pill, colors);
    return toolkit_text_width(canvas, &measured) + 2 * PILL_PADDING_X + pill_dot(colors);
}

void setup_pill_draw(toolkit_canvas_t *canvas, const setup_pill_t *pill) {
    const pill_colors_t *colors = &pill_colors[pill->style];
    float height = setup_pill_height(canvas);
    toolkit_text_t text = pill_text(pill, colors);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { pill->x, pill->y, setup_pill_width(canvas, pill), height }, PILL_RADIUS, colors->fill, NULL, 0, 0 });
    if (colors->dot)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { pill->x + PILL_PADDING_X, pill->y + (height - DOT_SIZE) / 2, DOT_SIZE, DOT_SIZE }, DOT_SIZE / 2, colors->text, NULL, 0, 0 });
    toolkit_draw_text(canvas, &text);
}

typedef struct {
    float padding_x, padding_top, padding_bottom, minimum_height, gap, icon_size, title_size, text_size, text_top;
    toolkit_weight_t title_weight;
} card_metrics_t;

static const card_metrics_t card_metrics[] = {
    [SETUP_CARD_SETTING]  = { 18, 10, 10, 64, 16, 24, 14, 12.8f, 2, TOOLKIT_WEIGHT_MEDIUM },     /* .card */
    [SETUP_CARD_QUESTION] = { 20, 12, 12, 80, 18, 28, 16, 14, 4, TOOLKIT_WEIGHT_SEMIBOLD },      /* .privacy-choices .card */
};

#define CARD_GROUP_RADIUS     6.0f
#define CARD_BORDER           0x0AFFFFFFu   /* rgba(255, 255, 255, 0.04) */
#define CARD_STACKED_GAP      10.0f
#define CARD_STACKED_BOTTOM   14.0f
#define CARD_CONTROL_GAP      16.0f
#define CARD_TEXT_MINIMUM     160.0f

static float card_text_width(const setup_card_t *card, float width) {
    const card_metrics_t *metrics = &card_metrics[card->style];
    float control = card->below > 0 || card->control_width <= 0 ? 0 : card->control_width + CARD_CONTROL_GAP;
    return width - 2 * metrics->padding_x - metrics->icon_size - metrics->gap - control;
}

static float card_heading_height(toolkit_canvas_t *canvas, const setup_card_t *card, float width) {
    const card_metrics_t *metrics = &card_metrics[card->style];
    toolkit_text_t text = { card->text, 0, 0, metrics->text_size, TOOLKIT_WEIGHT_REGULAR, 0, card_text_width(card, width) };
    float height = toolkit_text_line_height(canvas, metrics->title_size) + metrics->text_top + toolkit_text_height(canvas, &text);
    return height > metrics->icon_size ? height : metrics->icon_size;
}

float setup_card_height(toolkit_canvas_t *canvas, const setup_card_t *card, float width) {
    const card_metrics_t *metrics = &card_metrics[card->style];
    float heading = card_heading_height(canvas, card, width);
    if (card->below > 0) return metrics->padding_top + heading + CARD_STACKED_GAP + card->below + CARD_STACKED_BOTTOM;
    float height = metrics->padding_top + heading + metrics->padding_bottom;
    return height > metrics->minimum_height ? height : metrics->minimum_height;
}

void setup_card_fit(toolkit_canvas_t *canvas, setup_card_t *card, float width, float control_height) {
    const card_metrics_t *metrics = &card_metrics[card->style];
    float title = toolkit_text_width(canvas, &(toolkit_text_t){ card->title, 0, 0, metrics->title_size, metrics->title_weight, 0, 0 });
    card->below = 0;
    if (card_text_width(card, width) < (title > CARD_TEXT_MINIMUM ? title : CARD_TEXT_MINIMUM)) card->below = control_height;
}

/* .card-group: 2 px apart, only the group's outer corners round; a rounded box one radius taller, clipped to the card, squares the inner ones. */
static void card_background(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, setup_card_position_t position) {
    toolkit_box_t box = { *area, CARD_GROUP_RADIUS, TOOLKIT_COLOR_CARD, NULL, CARD_BORDER, 1 };
    if (position == SETUP_CARD_MIDDLE) box.radius = 0;
    if (position == SETUP_CARD_FIRST || position == SETUP_CARD_LAST) box.area.height += CARD_GROUP_RADIUS;
    if (position == SETUP_CARD_LAST) box.area.y -= CARD_GROUP_RADIUS;
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, area);
    toolkit_draw_box(canvas, &box);
    toolkit_clip_restore(canvas, &saved);
}

toolkit_rectangle_t setup_card_draw(toolkit_canvas_t *canvas, const setup_card_t *card, const toolkit_rectangle_t *area, setup_card_position_t position) {
    const card_metrics_t *metrics = &card_metrics[card->style];
    card_background(canvas, area, position);
    float heading = card_heading_height(canvas, card, area->width), x = area->x + metrics->padding_x;
    float top = card->below > 0 ? area->y + metrics->padding_top : area->y + (area->height - heading) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ card->icon, { x, top + (heading - metrics->icon_size) / 2, metrics->icon_size, metrics->icon_size },
                                                 TOOLKIT_COLOR_TEXT_PRIMARY });
    float text_x = x + metrics->icon_size + metrics->gap;
    float title = toolkit_draw_text(canvas, &(toolkit_text_t){ card->title, text_x, top, metrics->title_size, metrics->title_weight, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    toolkit_draw_text(canvas, &(toolkit_text_t){ card->text, text_x, top + title + metrics->text_top, metrics->text_size, TOOLKIT_WEIGHT_REGULAR,
                                                 TOOLKIT_COLOR_TEXT_SECONDARY, card_text_width(card, area->width) });
    if (card->below > 0) return (toolkit_rectangle_t){ text_x, top + heading + CARD_STACKED_GAP, area->x + area->width - metrics->padding_x - text_x, card->below };
    float right = area->x + area->width - metrics->padding_x;
    return (toolkit_rectangle_t){ right - card->control_width, area->y, card->control_width, area->height };
}

/* The bytes of rest that fit on one line of text->maximum_width (all of it when that is 0), broken at a space; line gets them. */
static size_t line_fit(toolkit_canvas_t *canvas, const toolkit_text_t *text, const char *rest, char *line) {
    toolkit_text_t piece = *text;
    piece.text = line;
    piece.maximum_width = 0;
    size_t fitting = 0;
    for (const char *space = rest;; space++) {
        space = strchr(space, ' ');
        size_t candidate = space ? (size_t)(space - rest) : strlen(rest);
        if (candidate >= LINE_CAPACITY) break;
        memcpy(line, rest, candidate);
        line[candidate] = '\0';
        if (fitting && text->maximum_width > 0 && toolkit_text_width(canvas, &piece) > text->maximum_width) break;
        fitting = candidate;
        if (!space) break;
    }
    line[fitting] = '\0';
    return fitting;
}

float setup_centred_lines(toolkit_canvas_t *canvas, const toolkit_text_t *text, float centre, int draw) {
    char line[LINE_CAPACITY];
    toolkit_text_t piece = *text;
    piece.text = line;
    piece.maximum_width = 0;
    float line_height = toolkit_text_line_height(canvas, text->size), height = 0;
    for (const char *rest = text->text; *rest; height += line_height) {
        size_t fitting = line_fit(canvas, text, rest, line);
        if (!fitting) break;
        piece.x = centre - toolkit_text_width(canvas, &piece) / 2;
        piece.y = text->y + height;
        if (draw) toolkit_draw_text(canvas, &piece);
        for (rest += fitting; *rest == ' '; rest++) {}
    }
    return height;
}

float setup_centred_text(toolkit_canvas_t *canvas, toolkit_text_t text, float centre) {
    return setup_centred_lines(canvas, &text, centre, 1);
}

void setup_glow_draw(toolkit_canvas_t *canvas, const setup_glow_t *glow) {
    toolkit_gradient_stop_t stops[] = { { 0, glow->color }, { 1, glow->color & 0x00FFFFFFu } };
    const toolkit_rectangle_t *area = &glow->area;
    toolkit_gradient_t gradient = { { area->x - glow->spread, area->y + glow->drop - glow->spread, area->width + 2 * glow->spread, area->height + 2 * glow->spread },
                                    1, 0.5f, 0.5f, 0, 0, 0.5f, 0.5f, stops, 2 };
    toolkit_draw_gradient(canvas, &gradient);
}

void setup_size_format(uint64_t bytes, char *buffer, size_t capacity) {
    static const char *const units[] = { "MB", "GB", "TB" };
    uint64_t unit = SIZE_UNIT * SIZE_UNIT;
    size_t index = 0;
    while (index + 1 < sizeof(units) / sizeof(units[0]) && bytes >= unit * SIZE_UNIT) { unit *= SIZE_UNIT; index++; }
    uint64_t tenths = (bytes * SIZE_ONE_DECIMAL + unit / 2) / unit;
    if (tenths < SIZE_ONE_DECIMAL * SIZE_ONE_DECIMAL && index > 0 && tenths % SIZE_ONE_DECIMAL != 0)
        snprintf(buffer, capacity, "%llu.%llu %s", (unsigned long long)(tenths / SIZE_ONE_DECIMAL), (unsigned long long)(tenths % SIZE_ONE_DECIMAL), units[index]);
    else snprintf(buffer, capacity, "%llu %s", (unsigned long long)((tenths + SIZE_ONE_DECIMAL / 2) / SIZE_ONE_DECIMAL), units[index]);
}

float setup_hint_draw(toolkit_canvas_t *canvas, const char *icon, const char *text, const toolkit_rectangle_t *area) {
    toolkit_text_t hint = { text, area->x + HINT_ICON_SIZE + HINT_ICON_GAP, area->y, HINT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY,
                            area->width - HINT_ICON_SIZE - HINT_ICON_GAP };
    float line = toolkit_text_line_height(canvas, HINT_TEXT_SIZE);
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { area->x, area->y + (line - HINT_ICON_SIZE) / 2, HINT_ICON_SIZE, HINT_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    return toolkit_draw_text(canvas, &hint);
}

float setup_scroll_begin(toolkit_canvas_t *canvas, setup_scroll_t *scroll, const toolkit_rectangle_t *area) {
    float maximum = scroll->content_height - area->height;
    if (scroll->offset > maximum) scroll->offset = maximum;
    if (scroll->offset < 0) scroll->offset = 0;
    toolkit_region(canvas, &(toolkit_region_t){ *area, 0, &scroll->offset, 0 });
    scroll->saved = toolkit_clip_narrow(canvas, area);
    return area->y - scroll->offset;
}

void setup_scroll_end(toolkit_canvas_t *canvas, setup_scroll_t *scroll, const toolkit_rectangle_t *area, float content_bottom) {
    toolkit_clip_restore(canvas, &scroll->saved);
    scroll->content_height = content_bottom - (area->y - scroll->offset);
    if (scroll->content_height > area->height) {   /* a thin bar beside the area shows there is more */
        float thumb = area->height * area->height / scroll->content_height;
        float share = scroll->offset / (scroll->content_height - area->height);
        float y = area->y + (area->height - thumb) * (share < 1 ? share : 1);
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + area->width + SCROLL_BAR_GAP, y, SCROLL_BAR_WIDTH, thumb }, SCROLL_BAR_WIDTH / 2, SCROLL_BAR_COLOR,
                                                   NULL, 0, 0 });
    }
    toolkit_rectangle_t focused;
    if (!toolkit_focus_moved_area(canvas, &focused)) return;
    float before = scroll->offset;
    if (focused.y + focused.height > area->y + area->height) scroll->offset += focused.y + focused.height - (area->y + area->height);
    if (focused.y < area->y) scroll->offset -= area->y - focused.y;
    if (scroll->offset != before) toolkit_redraw_after(canvas, 0);
}
