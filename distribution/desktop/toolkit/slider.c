/* distribution/desktop/toolkit/slider.c — the slider of docs/design/mockups.css (.slider): a thin track, an accent fill and a round knob. */
#include "toolkit_private.h"
#include <math.h>
#include <stdio.h>

#define TRACK_HEIGHT     4.0f
#define TRACK_COLOR      0x33FFFFFFu   /* rgba(255,255,255,0.2) */
#define KNOB_SIZE        20.0f
#define KNOB_BORDER      5.0f
#define KNOB_BORDER_HOVER 4.0f         /* the inner dot grows under the pointer, like WinUI */
#define KNOB_FILL        0xFF454545u
#define KNOB_SHADOW      0x4D000000u   /* box-shadow: 0 0 0 1px rgba(0,0,0,0.3) */
#define SLIDER_VALUE_TEXT 24

static float value_clamped(const toolkit_slider_t *slider, float value) {
    if (slider->step > 0) value = slider->minimum + roundf((value - slider->minimum) / slider->step) * slider->step;
    return value < slider->minimum ? slider->minimum : value > slider->maximum ? slider->maximum : value;
}

static void knob_draw(toolkit_canvas_t *canvas, float x, float middle, uint32_t state) {
    toolkit_rectangle_t knob = { x - KNOB_SIZE / 2, middle - KNOB_SIZE / 2, KNOB_SIZE, KNOB_SIZE };
    toolkit_draw_box(canvas, &(toolkit_box_t){ { knob.x - 1, knob.y - 1, KNOB_SIZE + 2, KNOB_SIZE + 2 }, KNOB_SIZE / 2 + 1, KNOB_SHADOW, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ knob, KNOB_SIZE / 2, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    float border = (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED)) ? KNOB_BORDER_HOVER : KNOB_BORDER, inner = KNOB_SIZE - 2 * border;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { knob.x + border, knob.y + border, inner, inner }, inner / 2, KNOB_FILL, NULL, 0, 0 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &knob, KNOB_SIZE / 2);
}

int toolkit_slider(toolkit_canvas_t *canvas, const toolkit_slider_t *slider) {
    const toolkit_rectangle_t *area = &slider->area;
    float before = *slider->value, left = area->x + KNOB_SIZE / 2, width = area->width - KNOB_SIZE, range = slider->maximum - slider->minimum;
    toolkit_next_t next = toolkit_next_take(canvas);
    next.role = TOOLKIT_ROLE_SLIDER;
    char value_text[SLIDER_VALUE_TEXT];
    snprintf(value_text, sizeof(value_text), "%g", (double)before);
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE | TOOLKIT_REGION_ADJUSTABLE, NULL, 0 }, &next, value_text);
    float value = before + (float)toolkit_region_last_step(canvas) * slider->step;
    float pointer_x, pointer_y;
    toolkit_pointer_position(canvas, &pointer_x, &pointer_y);
    if ((state & TOOLKIT_DRAGGED) && width > 0) value = slider->minimum + (pointer_x - left) / width * range;
    value = value_clamped(slider, value);
    *slider->value = value;
    float fraction = range > 0 ? (value - slider->minimum) / range : 0, middle = area->y + area->height / 2;
    toolkit_rectangle_t track = { left, middle - TRACK_HEIGHT / 2, width, TRACK_HEIGHT };
    toolkit_draw_box(canvas, &(toolkit_box_t){ track, TRACK_HEIGHT / 2, TRACK_COLOR, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { left, track.y, width * fraction, TRACK_HEIGHT }, TRACK_HEIGHT / 2, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    knob_draw(canvas, left + width * fraction, middle, state);
    return value != before;
}
