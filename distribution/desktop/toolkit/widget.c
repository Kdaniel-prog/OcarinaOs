/* distribution/desktop/toolkit/widget.c — buttons and text fields in the Windows 11 dark style of docs/design/mockups.css. */
#include "toolkit_private.h"
#include <string.h>

#define CONTROL_RADIUS        4.0f
#define CONTROL_TEXT_SIZE     14.0f
#define CONTROL_ICON_SIZE     16.0f
#define CONTROL_GAP           8.0f
#define CONTROL_PADDING       12.0f
#define FOCUS_RING_OFFSET     3.0f
#define FOCUS_RING_WIDTH      2.0f
#define FIELD_UNDERLINE       2.0f
#define CARET_WIDTH           1.0f
#define UTF8_CONTINUATION_MASK 0xC0
#define UTF8_CONTINUATION     0x80
#define ACCENT_HOVER          0xE64CC2FFu   /* the accent at 90% and 80% */
#define ACCENT_PRESSED        0xCC4CC2FFu
#define PASSWORD_DOT_SIZE     10.0f         /* .password-dots: 18 px dots with 3 px letter spacing */
#define PASSWORD_DOT_PITCH    13.5f
#define PASSWORD_EYE_WIDTH    32.0f
#define PASSWORD_EYE_HEIGHT   28.0f
#define DANGER                0xFFC42B1Cu   /* .button.danger */
#define DANGER_HOVER          0xE6C42B1Cu
#define DANGER_PRESSED        0xCCC42B1Cu

typedef struct {
    toolkit_color_t fill, hover, pressed, text;
} button_colors_t;

#define BUTTON_DISABLED (TOOLKIT_BUTTON_DANGER + 1)

static const button_colors_t button_colors[] = {
    [TOOLKIT_BUTTON_STANDARD] = { TOOLKIT_COLOR_CONTROL, TOOLKIT_COLOR_CONTROL_HOVER, TOOLKIT_COLOR_CONTROL_PRESSED, TOOLKIT_COLOR_TEXT_PRIMARY },
    [TOOLKIT_BUTTON_ACCENT]   = { TOOLKIT_COLOR_ACCENT, ACCENT_HOVER, ACCENT_PRESSED, TOOLKIT_COLOR_TEXT_ON_ACCENT },
    [TOOLKIT_BUTTON_DANGER]   = { DANGER, DANGER_HOVER, DANGER_PRESSED, TOOLKIT_COLOR_TEXT_PRIMARY },
    [BUTTON_DISABLED]         = { TOOLKIT_COLOR_CARD, TOOLKIT_COLOR_CARD, TOOLKIT_COLOR_CARD, TOOLKIT_COLOR_TEXT_TERTIARY },
};

void toolkit_draw_focus_ring(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area, float radius) {
    toolkit_box_t ring = {
        { area->x - FOCUS_RING_OFFSET, area->y - FOCUS_RING_OFFSET, area->width + 2 * FOCUS_RING_OFFSET, area->height + 2 * FOCUS_RING_OFFSET },
        radius + FOCUS_RING_OFFSET, 0, NULL, TOOLKIT_COLOR_TEXT_PRIMARY, FOCUS_RING_WIDTH,
    };
    toolkit_draw_box(canvas, &ring);
}

static float size_or_default(float size) {
    return size > 0 ? size : CONTROL_TEXT_SIZE;
}

static void button_content(toolkit_canvas_t *canvas, const toolkit_button_t *button, toolkit_color_t color) {
    const toolkit_rectangle_t *area = &button->area;
    toolkit_text_t label = { button->label, 0, 0, size_or_default(button->text_size),
                             button->style != TOOLKIT_BUTTON_STANDARD ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, color, 0 };
    float label_width = button->label ? toolkit_text_width(canvas, &label) : 0;
    float icon_width = button->icon ? CONTROL_ICON_SIZE : 0;
    float gap = label_width > 0 && icon_width > 0 ? CONTROL_GAP : 0;
    float x = area->x + (area->width - label_width - gap - icon_width) / 2;
    float label_x = button->icon_leading ? x + icon_width + gap : x, icon_x = button->icon_leading ? x : x + label_width + gap;
    if (button->label) {
        label.x = label_x;
        label.y = area->y + (area->height - toolkit_text_line_height(canvas, label.size)) / 2;
        toolkit_draw_text(canvas, &label);
    }
    if (button->icon) {
        toolkit_icon_t icon = { button->icon, { icon_x, area->y + (area->height - CONTROL_ICON_SIZE) / 2, CONTROL_ICON_SIZE, CONTROL_ICON_SIZE }, color };
        toolkit_draw_icon(canvas, &icon);
    }
}

int toolkit_button(toolkit_canvas_t *canvas, const toolkit_button_t *button) {
    uint32_t flags = button->disabled ? TOOLKIT_REGION_DISABLED : TOOLKIT_REGION_FOCUSABLE;
    toolkit_next_t next = toolkit_next_take(canvas);
    if (!next.name) next.name = button->label;
    if (next.role == TOOLKIT_ROLE_NONE) next.role = TOOLKIT_ROLE_BUTTON;
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ button->area, flags, NULL, 0 }, &next, NULL);
    const button_colors_t *colors = &button_colors[button->disabled ? BUTTON_DISABLED : button->style];
    toolkit_color_t fill = (state & TOOLKIT_PRESSED) ? colors->pressed : (state & TOOLKIT_HOVERED) ? colors->hover : colors->fill;
    toolkit_color_t stroke = button->disabled ? TOOLKIT_COLOR_STROKE_SUBTLE : button->style == TOOLKIT_BUTTON_STANDARD ? TOOLKIT_COLOR_STROKE_CONTROL : 0;
    float radius = button->radius > 0 ? button->radius : CONTROL_RADIUS;
    toolkit_draw_box(canvas, &(toolkit_box_t){ button->area, radius, fill, NULL, stroke, 1 });
    button_content(canvas, button, colors->text);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &button->area, radius);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

/* Applies the backspaces and typed text that arrived since the last frame. */
static int field_edit(toolkit_canvas_t *canvas, const toolkit_text_field_t *field) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    size_t length = strlen(field->text);
    int changed = 0;
    for (; interaction->pending_backspace > 0 && length > 0; interaction->pending_backspace--, changed = 1) {
        while (length > 0 && ((unsigned char)field->text[length - 1] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION) length--;
        if (length > 0) length--;
        field->text[length] = 0;
    }
    size_t typed = (size_t)interaction->pending_text_length;
    if (typed > 0 && length + typed < (size_t)field->capacity) {
        memcpy(field->text + length, interaction->pending_text, typed + 1);
        changed = 1;
    }
    interaction->pending_text_length = interaction->pending_backspace = 0;
    return changed;
}

typedef struct {
    float left, right;                /* the text runs between them */
    int   focused, dots;              /* dots: a hidden password */
} field_content_t;

static int utf8_character_count(const char *text) {
    int count = 0;
    for (; *text; text++) count += ((unsigned char)*text & UTF8_CONTINUATION_MASK) != UTF8_CONTINUATION;
    return count;
}

/* .password-dots: one dot per character instead of the text; returns where the caret goes. */
static float password_dots_draw(toolkit_canvas_t *canvas, const char *text, float left, float middle) {
    int count = utf8_character_count(text);
    for (int index = 0; index < count; index++)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { left + index * PASSWORD_DOT_PITCH, middle - PASSWORD_DOT_SIZE / 2, PASSWORD_DOT_SIZE, PASSWORD_DOT_SIZE },
                                                   PASSWORD_DOT_SIZE / 2, TOOLKIT_COLOR_TEXT_PRIMARY, NULL, 0, 0 });
    return left + count * PASSWORD_DOT_PITCH;
}

static void field_text(toolkit_canvas_t *canvas, const toolkit_text_field_t *field, const field_content_t *content) {
    const toolkit_rectangle_t *area = &field->area;
    int empty = field->text[0] == 0;
    float size = size_or_default(field->text_size), line_height = toolkit_text_line_height(canvas, size);
    toolkit_text_t text = { empty ? field->placeholder : field->text, content->left, area->y + (area->height - line_height) / 2,
                            size, TOOLKIT_WEIGHT_REGULAR, empty ? TOOLKIT_COLOR_TEXT_SECONDARY : TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_rectangle_t inside = { content->left, area->y, content->right - content->left, area->height };
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &inside);
    float caret_x = content->left;
    if (content->dots && !empty) caret_x = password_dots_draw(canvas, field->text, content->left, area->y + area->height / 2);
    else {
        toolkit_draw_text(canvas, &text);
        if (!empty) caret_x += toolkit_text_width(canvas, &text);
    }
    if (content->focused)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { caret_x, text.y, CARET_WIDTH, line_height }, 0, TOOLKIT_COLOR_TEXT_PRIMARY, NULL, 0, 0 });
    toolkit_clip_restore(canvas, &saved);
}

/* The box, the focus underline and the leading icon; returns the field's state with the content's left edge filled in. */
static uint32_t field_frame(toolkit_canvas_t *canvas, const toolkit_text_field_t *field, field_content_t *content) {
    const toolkit_rectangle_t *area = &field->area;
    toolkit_next_t next = toolkit_next_take(canvas);
    if (!next.name) next.name = field->placeholder;
    next.role = TOOLKIT_ROLE_EDIT;
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE | TOOLKIT_REGION_TEXT_INPUT, NULL, 0 }, &next, NULL);
    content->focused = toolkit_region_last_has_focus(canvas);
    toolkit_color_t fill = content->focused ? TOOLKIT_COLOR_FIELD_FOCUSED : (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL_HOVER : TOOLKIT_COLOR_CONTROL;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, fill, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    if (content->focused)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + CONTROL_RADIUS, area->y + area->height - FIELD_UNDERLINE, area->width - 2 * CONTROL_RADIUS, FIELD_UNDERLINE },
                                                   0, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    content->left = area->x + CONTROL_PADDING;
    content->right = area->x + area->width - CONTROL_PADDING;
    if (field->icon) {
        toolkit_icon_t icon = { field->icon, { content->left, area->y + (area->height - CONTROL_ICON_SIZE) / 2, CONTROL_ICON_SIZE, CONTROL_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY };
        toolkit_draw_icon(canvas, &icon);
        content->left += CONTROL_ICON_SIZE + CONTROL_GAP;
    }
    return state;
}

int toolkit_text_field(toolkit_canvas_t *canvas, const toolkit_text_field_t *field) {
    field_content_t content = { 0 };
    uint32_t state = field_frame(canvas, field, &content);
    int changed = content.focused ? field_edit(canvas, field) : 0;
    field_text(canvas, field, &content);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &field->area, CONTROL_RADIUS);
    return changed;
}

/* The eye takes clicks but no keyboard focus, so typing stays in the field. */
static void password_eye(toolkit_canvas_t *canvas, const toolkit_password_field_t *password, const toolkit_rectangle_t *eye) {
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *eye, 0, NULL, 0 });
    if (state & TOOLKIT_ACTIVATED) *password->hidden = !*password->hidden;
    if (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED))
        toolkit_draw_box(canvas, &(toolkit_box_t){ *eye, CONTROL_RADIUS, (state & TOOLKIT_PRESSED) ? TOOLKIT_COLOR_CONTROL_PRESSED : TOOLKIT_COLOR_CONTROL_HOVER, NULL, 0, 0 });
    float inset = (eye->width - CONTROL_ICON_SIZE) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ *password->hidden ? "ic_fluent_eye_20_regular" : "ic_fluent_eye_off_20_regular",
                                                 { eye->x + inset, eye->y + (eye->height - CONTROL_ICON_SIZE) / 2, CONTROL_ICON_SIZE, CONTROL_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_SECONDARY });
}

int toolkit_password_field(toolkit_canvas_t *canvas, const toolkit_password_field_t *password) {
    const toolkit_text_field_t *field = &password->field;
    field_content_t content = { 0 };
    uint32_t state = field_frame(canvas, field, &content);
    int changed = content.focused ? field_edit(canvas, field) : 0;
    content.dots = *password->hidden;
    content.right -= PASSWORD_EYE_WIDTH;
    field_text(canvas, field, &content);
    float eye_inset = (field->area.height - PASSWORD_EYE_HEIGHT) / 2;
    toolkit_rectangle_t eye = { field->area.x + field->area.width - eye_inset - PASSWORD_EYE_WIDTH, field->area.y + eye_inset, PASSWORD_EYE_WIDTH, PASSWORD_EYE_HEIGHT };
    password_eye(canvas, password, &eye);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &field->area, CONTROL_RADIUS);
    return changed;
}
