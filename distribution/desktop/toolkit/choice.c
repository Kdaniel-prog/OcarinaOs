/* distribution/desktop/toolkit/choice.c — toggle switches, radio and checkbox marks, checkboxes, selectable cards, segmented controls, progress bars (docs/design/mockups.css). */
#include "toolkit_private.h"
#include <stdio.h>

#define CONTROL_TEXT_SIZE      14.0f
#define CONTROL_RADIUS         4.0f
#define MARK_BORDER            0xFFB0B0B0u   /* .radio and .checkbox: 1px solid #b0b0b0 */
#define MARK_BORDER_DISABLED   0x5CFFFFFFu
#define MARK_RING_SHARE        0.3f          /* .radio.on: a 6 px accent ring on a 20 px circle */
#define CHECKBOX_STROKE        1.5f
#define CHECKBOX_GLYPH_SHARE   0.64f         /* a 14 px tick in a 22 px box */
#define CHECKBOX_LOCKED        0x734CC2FFu   /* .checkbox.locked: the accent at 45% */
#define LABEL_GAP           12.0f
#define CHECKBOX_SIZE          22.0f
#define TOGGLE_TRACK_WIDTH     40.0f
#define TOGGLE_TRACK_HEIGHT    20.0f
#define TOGGLE_KNOB_OFF        10.0f
#define TOGGLE_KNOB_ON         12.0f
#define TOGGLE_KNOB_GROWTH     2.0f          /* the knob grows under the pointer and widens while pressed, like WinUI */
#define TOGGLE_KNOB_INSET_OFF  4.0f
#define TOGGLE_KNOB_INSET_ON   5.0f
#define TOGGLE_KNOB_COLOR      0xFFD0D0D0u
#define ACCENT_HOVER           0xE64CC2FFu
#define DISABLED_FILL          0x28FFFFFFu
#define CARD_RADIUS            8.0f
#define CARD_STROKE_WIDTH      1.0f
#define CARD_CHOSEN_STROKE     2.0f
#define CARD_CHOSEN_ANGLE      160.0f
#define CARD_PRESSED           0x0AFFFFFFu
#define CARD_DISABLED_FILL     0x06FFFFFFu
#define CARD_TICKED_FILL       0x144CC2FFu   /* .app-card.checked */
#define CARD_TICKED_STROKE     0x804CC2FFu
#define ROW_MARKER_WIDTH       3.0f
#define ROW_MARKER_HEIGHT      18.0f
#define ROW_MARKER_RADIUS      1.5f
#define SEGMENTED_RADIUS       6.0f
#define SEGMENTED_INSET        3.0f
#define SEGMENTED_FILL         0x38000000u   /* --surface-sunken */
#define SEGMENT_SELECTED_FILL  0x1AFFFFFFu
#define SEGMENT_UNDERLINE      2.0f
#define SEGMENT_ICON_SIZE      16.0f
#define SEGMENT_ICON_GAP       8.0f
#define PERMISSION_SEGMENT_HEIGHT 44.0f
#define PERMISSION_MINIMUM_WIDTH  96.0f
#define PERMISSION_PADDING_X   12.0f
#define PERMISSION_ICON_GAP    6.0f
#define PERMISSION_RADIUS      6.0f
#define PERMISSION_OUTER_RADIUS 8.0f
#define PERMISSION_INSET       4.0f          /* the 1 px border and 3 px padding */
#define PROGRESS_TRACK         0x1AFFFFFFu
#define PROGRESS_ANGLE         90.0f

static const toolkit_gradient_stop_t chosen_stops[] = { { 0, 0x2E4CC2FFu }, { 1, 0x0F4CC2FFu } };   /* rgba(76,194,255,0.18) to 0.06 */
static const toolkit_gradient_stop_t progress_stops[] = { { 0, 0xFF8C52FFu }, { 1, 0xFF4CC2FFu } };

static float centred(float start, float outer, float inner) {
    return start + (outer - inner) / 2;
}

static uint32_t region_flags(int disabled, int checked) {
    if (disabled) return TOOLKIT_REGION_DISABLED;
    return TOOLKIT_REGION_FOCUSABLE | (checked ? TOOLKIT_REGION_CHECKED : 0);
}

void toolkit_draw_radio(toolkit_canvas_t *canvas, const toolkit_mark_t *mark) {
    const toolkit_rectangle_t *area = &mark->area;
    float radius = area->width / 2;
    if (!mark->checked) {
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, 0, NULL, mark->disabled ? MARK_BORDER_DISABLED : MARK_BORDER, 1 });
        return;
    }
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, mark->disabled ? DISABLED_FILL : TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    float ring = area->width * MARK_RING_SHARE, inner = area->width - 2 * ring;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + ring, area->y + ring, inner, inner }, inner / 2, TOOLKIT_COLOR_TEXT_ON_ACCENT, NULL, 0, 0 });
}

void toolkit_draw_checkbox(toolkit_canvas_t *canvas, const toolkit_mark_t *mark) {
    const toolkit_rectangle_t *area = &mark->area;
    if (!mark->checked) {
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, 0, NULL, mark->disabled ? MARK_BORDER_DISABLED : MARK_BORDER, CHECKBOX_STROKE });
        return;
    }
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, mark->disabled ? CHECKBOX_LOCKED : TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    float glyph = area->width * CHECKBOX_GLYPH_SHARE;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_checkmark_16_filled",
                                                 { centred(area->x, area->width, glyph), centred(area->y, area->height, glyph), glyph, glyph },
                                                 TOOLKIT_COLOR_TEXT_ON_ACCENT });
}

static void toggle_knob(toolkit_canvas_t *canvas, const toolkit_rectangle_t *track, int on, uint32_t state) {
    float size = on ? TOGGLE_KNOB_ON : TOGGLE_KNOB_OFF;
    if (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED)) size += TOGGLE_KNOB_GROWTH;
    float width = size + ((state & TOOLKIT_PRESSED) ? TOGGLE_KNOB_GROWTH : 0);
    float inset = (on ? TOGGLE_KNOB_INSET_ON : TOGGLE_KNOB_INSET_OFF) - (size - (on ? TOGGLE_KNOB_ON : TOGGLE_KNOB_OFF)) / 2;
    float x = on ? track->x + track->width - inset - width : track->x + inset;
    toolkit_color_t color = on ? TOOLKIT_COLOR_TEXT_ON_ACCENT : TOGGLE_KNOB_COLOR;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, centred(track->y, track->height, size), width, size }, size / 2, color, NULL, 0, 0 });
}

int toolkit_toggle(toolkit_canvas_t *canvas, const toolkit_toggle_t *toggle) {
    const toolkit_rectangle_t *area = &toggle->area;
    toolkit_next_t next = toolkit_next_take(canvas);
    char name[TOOLKIT_SPOKEN_NAME];
    snprintf(name, sizeof(name), "%s, %s", next.name ? next.name : "", *toggle->on ? "On" : "Off");
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ *area, region_flags(toggle->disabled, 0), NULL, 0 }, name, next.first_focus);
    int flipped = (state & TOOLKIT_ACTIVATED) != 0;
    if (flipped) *toggle->on = !*toggle->on;
    int on = *toggle->on;
    toolkit_rectangle_t track = { area->x + area->width - TOGGLE_TRACK_WIDTH, centred(area->y, area->height, TOGGLE_TRACK_HEIGHT),
                                  TOGGLE_TRACK_WIDTH, TOGGLE_TRACK_HEIGHT };
    toolkit_text_t label = { on ? "On" : "Off", 0, centred(area->y, area->height, toolkit_text_line_height(canvas, CONTROL_TEXT_SIZE)),
                             CONTROL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, toggle->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    label.x = track.x - LABEL_GAP - toolkit_text_width(canvas, &label);
    toolkit_draw_text(canvas, &label);
    toolkit_color_t fill = toggle->disabled ? (on ? DISABLED_FILL : 0) : on ? ((state & TOOLKIT_HOVERED) ? ACCENT_HOVER : TOOLKIT_COLOR_ACCENT)
                                            : (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL_HOVER : 0;
    toolkit_color_t stroke = on && !toggle->disabled ? 0 : toggle->disabled ? MARK_BORDER_DISABLED : MARK_BORDER;
    toolkit_draw_box(canvas, &(toolkit_box_t){ track, TOGGLE_TRACK_HEIGHT / 2, fill, NULL, stroke, 1 });
    toggle_knob(canvas, &track, on, state);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &track, TOGGLE_TRACK_HEIGHT / 2);
    return flipped;
}

int toolkit_checkbox(toolkit_canvas_t *canvas, const toolkit_checkbox_t *checkbox) {
    const toolkit_rectangle_t *area = &checkbox->area;
    toolkit_next_t next = toolkit_next_take(canvas);
    char name[TOOLKIT_SPOKEN_NAME];
    snprintf(name, sizeof(name), "%s, %s", next.name ? next.name : checkbox->label, *checkbox->checked ? "checked" : "not checked");
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ *area, region_flags(checkbox->disabled, 0), NULL, 0 }, name, next.first_focus);
    int toggled = (state & TOOLKIT_ACTIVATED) != 0;
    if (toggled) *checkbox->checked = !*checkbox->checked;
    float size = checkbox->text_size > 0 ? checkbox->text_size : CONTROL_TEXT_SIZE, box = CHECKBOX_SIZE;
    toolkit_rectangle_t mark = { area->x, centred(area->y, area->height, box), box, box };
    if (!*checkbox->checked && (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED)))
        toolkit_draw_box(canvas, &(toolkit_box_t){ mark, CONTROL_RADIUS, (state & TOOLKIT_PRESSED) ? TOOLKIT_COLOR_CONTROL_PRESSED : TOOLKIT_COLOR_CONTROL_HOVER, NULL, 0, 0 });
    toolkit_draw_checkbox(canvas, &(toolkit_mark_t){ mark, *checkbox->checked, checkbox->disabled });
    toolkit_draw_text(canvas, &(toolkit_text_t){ checkbox->label, mark.x + box + LABEL_GAP, centred(area->y, area->height, toolkit_text_line_height(canvas, size)), size, TOOLKIT_WEIGHT_SEMIBOLD,
                                                 checkbox->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, CONTROL_RADIUS);
    return toggled;
}

static toolkit_color_t card_rest_fill(const toolkit_card_t *card, uint32_t state) {
    if (card->flags & TOOLKIT_CARD_DISABLED) return CARD_DISABLED_FILL;
    if (state & TOOLKIT_PRESSED) return CARD_PRESSED;
    if (state & TOOLKIT_HOVERED) return TOOLKIT_COLOR_CARD_HOVER;
    return (card->flags & TOOLKIT_CARD_QUIET) || card->style == TOOLKIT_CARD_ROW ? 0 : TOOLKIT_COLOR_CARD;
}

static void card_chosen(toolkit_canvas_t *canvas, const toolkit_card_t *card, float radius, uint32_t state) {
    const toolkit_rectangle_t *area = &card->area;
    if (card->style == TOOLKIT_CARD_ROW) {
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, TOOLKIT_COLOR_ACCENT_TINT, NULL, 0, 0 });
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, centred(area->y, area->height, ROW_MARKER_HEIGHT), ROW_MARKER_WIDTH, ROW_MARKER_HEIGHT },
                                                   ROW_MARKER_RADIUS, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
        return;
    }
    if (card->style == TOOLKIT_CARD_TICK) {
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, CARD_TICKED_FILL, NULL, CARD_TICKED_STROKE, CARD_STROKE_WIDTH });
        return;
    }
    toolkit_gradient_t fill = { .area = *area, .stops = chosen_stops, .stop_count = sizeof(chosen_stops) / sizeof(chosen_stops[0]) };
    toolkit_gradient_set_angle(&fill, CARD_CHOSEN_ANGLE);
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, 0, &fill, TOOLKIT_COLOR_ACCENT, CARD_CHOSEN_STROKE });
    if (state & TOOLKIT_HOVERED) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, TOOLKIT_COLOR_CONTROL_PRESSED, NULL, 0, 0 });
}

uint32_t toolkit_card(toolkit_canvas_t *canvas, const toolkit_card_t *card) {
    int disabled = (card->flags & TOOLKIT_CARD_DISABLED) != 0, grouped = card->style == TOOLKIT_CARD_CHOICE ? card->group : 0;
    toolkit_next_t next = toolkit_next_take(canvas);
    char name[TOOLKIT_SPOKEN_NAME];
    snprintf(name, sizeof(name), "%s%s", next.name ? next.name : "", card->chosen && !grouped ? ", selected" : "");
    uint32_t state = (card->flags & TOOLKIT_CARD_STATIC) ? 0 : toolkit_region_with(canvas, &(toolkit_region_t){ card->area, region_flags(disabled, grouped && card->chosen), NULL, grouped },
                                         next.name ? name : NULL, next.first_focus);
    float radius = card->radius > 0 ? card->radius : CARD_RADIUS;
    if (card->chosen && !disabled) card_chosen(canvas, card, radius, state);
    else {
        int dashed = (card->flags & (TOOLKIT_CARD_QUIET | TOOLKIT_CARD_DISABLED)) != 0;
        toolkit_color_t stroke = card->style == TOOLKIT_CARD_ROW && !dashed ? 0 : TOOLKIT_COLOR_STROKE_SUBTLE;
        toolkit_box_t box = { card->area, radius, card_rest_fill(card, state), NULL, stroke, CARD_STROKE_WIDTH };
        if (dashed) toolkit_draw_dashed_box(canvas, &box);
        else toolkit_draw_box(canvas, &box);
    }
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &card->area, radius);
    return state;
}

static void segment_content(toolkit_canvas_t *canvas, const toolkit_segment_t *segment, const toolkit_rectangle_t *area, int selected) {
    toolkit_text_t label = { segment->label, 0, centred(area->y, area->height, toolkit_text_line_height(canvas, CONTROL_TEXT_SIZE)), CONTROL_TEXT_SIZE,
                             selected ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, selected ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float icon_width = segment->icon ? SEGMENT_ICON_SIZE + SEGMENT_ICON_GAP : 0;
    float x = centred(area->x, area->width, icon_width + toolkit_text_width(canvas, &label));
    if (segment->icon)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ segment->icon, { x, centred(area->y, area->height, SEGMENT_ICON_SIZE), SEGMENT_ICON_SIZE, SEGMENT_ICON_SIZE },
                                                     label.color });
    label.x = x + icon_width;
    toolkit_draw_text(canvas, &label);
}

static int segment_draw(toolkit_canvas_t *canvas, const toolkit_segmented_t *segmented, int index, const toolkit_rectangle_t *area) {
    int selected = *segmented->selected == index;
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ *area, region_flags(0, selected), NULL, segmented->group },
                                         segmented->segments[index].label, 0);
    if (selected) {
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, SEGMENT_SELECTED_FILL, NULL, 0, 0 });
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + CONTROL_RADIUS, area->y + area->height - SEGMENT_UNDERLINE, area->width - 2 * CONTROL_RADIUS,
                                                     SEGMENT_UNDERLINE }, 0, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    } else if (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED)) {
        toolkit_color_t fill = (state & TOOLKIT_PRESSED) ? TOOLKIT_COLOR_CONTROL_PRESSED : TOOLKIT_COLOR_CONTROL_HOVER;
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, fill, NULL, 0, 0 });
    }
    segment_content(canvas, &segmented->segments[index], area, selected);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, CONTROL_RADIUS);
    return (state & TOOLKIT_ACTIVATED) && !selected;
}

int toolkit_segmented(toolkit_canvas_t *canvas, const toolkit_segmented_t *segmented) {
    const toolkit_rectangle_t *area = &segmented->area;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, SEGMENTED_RADIUS, SEGMENTED_FILL, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    if (segmented->count < 1) return 0;
    float inner = area->width - 2 * SEGMENTED_INSET, width = (inner - (segmented->count - 1) * SEGMENTED_INSET) / segmented->count;
    int changed = 0;
    for (int index = 0; index < segmented->count; index++) {
        toolkit_rectangle_t segment = { area->x + SEGMENTED_INSET + index * (width + SEGMENTED_INSET), area->y + SEGMENTED_INSET, width,
                                        area->height - 2 * SEGMENTED_INSET };
        if (segment_draw(canvas, segmented, index, &segment)) { *segmented->selected = index; changed = 1; }
    }
    return changed;
}

typedef struct {
    toolkit_color_t fill, text;
} tone_colors_t;

static const tone_colors_t tone_colors[] = {
    [TOOLKIT_TONE_NEUTRAL]  = { 0x17FFFFFFu, TOOLKIT_COLOR_TEXT_PRIMARY },   /* rgba(255, 255, 255, 0.09) */
    [TOOLKIT_TONE_POSITIVE] = { 0x296CCB5Fu, 0xFF9BE28Fu },                  /* rgba(108, 203, 95, 0.16) */
    [TOOLKIT_TONE_NEGATIVE] = { 0x26FF6373u, 0xFFFF99A4u },                  /* rgba(255, 99, 115, 0.15), --danger */
};

/* Measured in the chosen (semibold) weight, so choosing never moves the segments. */
static float permission_option_width(toolkit_canvas_t *canvas, const toolkit_permission_option_t *option) {
    toolkit_text_t label = { option->segment.label, 0, 0, CONTROL_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, 0, 0 };
    float icon = option->segment.icon ? SEGMENT_ICON_SIZE + PERMISSION_ICON_GAP : 0;
    float width = 2 * PERMISSION_PADDING_X + icon + toolkit_text_width(canvas, &label);
    return width > PERMISSION_MINIMUM_WIDTH ? width : PERMISSION_MINIMUM_WIDTH;
}

float toolkit_permission_choice_height(void) {
    return PERMISSION_SEGMENT_HEIGHT + 2 * PERMISSION_INSET;
}

float toolkit_permission_choice_width(toolkit_canvas_t *canvas, const toolkit_permission_choice_t *choice) {
    float width = 2 * PERMISSION_INSET + (choice->count - 1) * SEGMENTED_INSET;
    for (int index = 0; index < choice->count; index++) width += permission_option_width(canvas, &choice->options[index]);
    return width;
}

static void permission_content(toolkit_canvas_t *canvas, const toolkit_segment_t *segment, const toolkit_rectangle_t *area, toolkit_color_t color, int chosen) {
    toolkit_text_t label = { segment->label, 0, centred(area->y, area->height, toolkit_text_line_height(canvas, CONTROL_TEXT_SIZE)), CONTROL_TEXT_SIZE,
                             chosen ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, color, 0 };
    float icon_width = segment->icon ? SEGMENT_ICON_SIZE + PERMISSION_ICON_GAP : 0;
    float x = centred(area->x, area->width, icon_width + toolkit_text_width(canvas, &label));
    if (segment->icon)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ segment->icon, { x, centred(area->y, area->height, SEGMENT_ICON_SIZE), SEGMENT_ICON_SIZE, SEGMENT_ICON_SIZE }, color });
    label.x = x + icon_width;
    toolkit_draw_text(canvas, &label);
}

static int permission_option_draw(toolkit_canvas_t *canvas, const toolkit_permission_choice_t *choice, int index, const toolkit_rectangle_t *area) {
    const toolkit_permission_option_t *option = &choice->options[index];
    int chosen = *choice->selected == index;
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, region_flags(0, chosen), NULL, choice->group });
    const tone_colors_t *colors = &tone_colors[option->tone];
    if (chosen) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, PERMISSION_RADIUS, colors->fill, NULL, colors->text, 1 });
    else if (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED))
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, PERMISSION_RADIUS, (state & TOOLKIT_PRESSED) ? TOOLKIT_COLOR_CONTROL_PRESSED : TOOLKIT_COLOR_CONTROL_HOVER,
                                                   NULL, 0, 0 });
    permission_content(canvas, &option->segment, area, chosen ? colors->text : TOOLKIT_COLOR_TEXT_SECONDARY, chosen);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, PERMISSION_RADIUS);
    return (state & TOOLKIT_ACTIVATED) && !chosen;
}

int toolkit_permission_choice(toolkit_canvas_t *canvas, const toolkit_permission_choice_t *choice) {
    toolkit_rectangle_t area = { choice->x, choice->y, toolkit_permission_choice_width(canvas, choice), toolkit_permission_choice_height() };
    toolkit_draw_box(canvas, &(toolkit_box_t){ area, PERMISSION_OUTER_RADIUS, SEGMENTED_FILL, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float x = area.x + PERMISSION_INSET;
    int changed = 0;
    for (int index = 0; index < choice->count; index++) {
        float width = permission_option_width(canvas, &choice->options[index]);
        toolkit_rectangle_t segment = { x, area.y + PERMISSION_INSET, width, PERMISSION_SEGMENT_HEIGHT };
        if (permission_option_draw(canvas, choice, index, &segment)) { *choice->selected = index; changed = 1; }
        x += width + SEGMENTED_INSET;
    }
    return changed;
}

void toolkit_draw_progress(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, float fraction) {
    float radius = area->height / 2, filled = area->width * (fraction < 0 ? 0 : fraction > 1 ? 1 : fraction);
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, PROGRESS_TRACK, NULL, 0, 0 });
    if (filled <= 0) return;
    toolkit_rectangle_t bar = { area->x, area->y, filled, area->height };
    toolkit_gradient_t fill = { .area = bar, .stops = progress_stops, .stop_count = sizeof(progress_stops) / sizeof(progress_stops[0]) };
    toolkit_gradient_set_angle(&fill, PROGRESS_ANGLE);
    toolkit_draw_box(canvas, &(toolkit_box_t){ bar, radius, 0, &fill, 0, 0 });
}
