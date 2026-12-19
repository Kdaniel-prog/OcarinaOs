/* distribution/desktop/toolkit/dropdown.c — dropdowns: the closed control on the page, the open list drawn over it after the page (docs/desktop/compositor.md#controls). */
#include "toolkit_private.h"
#include <xkbcommon/xkbcommon-keysyms.h>

#define CONTROL_RADIUS     4.0f
#define CONTROL_PADDING    12.0f
#define TEXT_SIZE          14.0f
#define DETAIL_SIZE        12.8f
#define CHEVRON_SIZE       12.0f
#define LIST_GAP           4.0f
#define LIST_RADIUS        8.0f
#define LIST_PADDING       4.0f
#define LIST_FILL          0xFA38383Eu   /* .dropdown-list: rgba(56, 56, 62, 0.98) */
#define OPTION_HEIGHT      44.0f
#define OPTION_GAP         2.0f
#define OPTION_PADDING_Y   4.0f
#define VISIBLE_OPTIONS    8             /* longer lists scroll */
#define MARKER_WIDTH       3.0f
#define MARKER_HEIGHT      18.0f
#define MARKER_RADIUS      1.5f

void toolkit_dropdown_close(toolkit_window_t *window) {
    window->dropdown.owner = TOOLKIT_NO_REGION;
    window->dropdown.scroll = 0;
}

static void dropdown_open(toolkit_window_t *window, const toolkit_dropdown_t *dropdown, int owner) {
    toolkit_dropdown_state_t *state = &window->dropdown;
    state->owner = owner;
    state->highlighted = *dropdown->selected;
    state->reveal = 1;
    state->scroll = 0;
    state->row_height = 0;
}

static void chevron_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *area) {
    float x = area->x + area->width - CONTROL_PADDING - CHEVRON_SIZE, y = area->y + (area->height - CHEVRON_SIZE) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_chevron_down_16_regular", { x, y, CHEVRON_SIZE, CHEVRON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
}

int toolkit_dropdown(toolkit_canvas_t *canvas, const toolkit_dropdown_t *dropdown) {
    toolkit_window_t *window = canvas->window;
    toolkit_dropdown_state_t *state = &window->dropdown;
    const toolkit_rectangle_t *area = &dropdown->area;
    int index = window->interaction.recording_count;
    int chosen = *dropdown->selected;
    const char *name = chosen >= 0 && chosen < dropdown->count ? dropdown->options[chosen].label : NULL;
    toolkit_next_t next = toolkit_next_take(canvas);
    const char *value = next.name ? name : NULL;
    if (!next.name) next.name = name;
    next.role = TOOLKIT_ROLE_COMBO_BOX;
    uint32_t region = toolkit_region_with(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 }, &next, value);
    if ((region & TOOLKIT_ACTIVATED) && state->owner != index) dropdown_open(window, dropdown, index);
    int open = state->owner == index, changed = state->changed == index;
    if (open) {
        state->owner_drawn = 1;
        state->anchor = *area;
        state->options = dropdown->options;
        state->count = dropdown->count;
        state->selected = dropdown->selected;
    }
    if (changed) state->changed = TOOLKIT_NO_REGION;
    toolkit_color_t fill = (region & TOOLKIT_PRESSED) ? TOOLKIT_COLOR_CONTROL_PRESSED : (region & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL_HOVER : TOOLKIT_COLOR_CARD_HOVER;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, fill, NULL, open ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    int selected = *dropdown->selected;
    if (selected >= 0 && selected < dropdown->count) {
        float maximum = area->width - 3 * CONTROL_PADDING - CHEVRON_SIZE;
        toolkit_clip_t saved = toolkit_clip_narrow(canvas, &(toolkit_rectangle_t){ area->x + CONTROL_PADDING, area->y, maximum, area->height });
        toolkit_draw_text(canvas, &(toolkit_text_t){ dropdown->options[selected].label, area->x + CONTROL_PADDING,
                                                     area->y + (area->height - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2, TEXT_SIZE,
                                                     TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
        toolkit_clip_restore(canvas, &saved);
    }
    chevron_draw(canvas, area);
    if (region & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, CONTROL_RADIUS);
    return changed;
}

static float option_height(toolkit_canvas_t *canvas, const toolkit_dropdown_state_t *state) {
    for (int index = 0; index < state->count; index++) {
        if (!state->options[index].detail) continue;
        float detailed = toolkit_text_line_height(canvas, TEXT_SIZE) + toolkit_text_line_height(canvas, DETAIL_SIZE) + 2 * OPTION_PADDING_Y;
        return detailed > OPTION_HEIGHT ? detailed : OPTION_HEIGHT;
    }
    return OPTION_HEIGHT;
}

static void option_choose(toolkit_window_t *window, int option) {
    toolkit_dropdown_state_t *state = &window->dropdown;
    if (option < 0 || option >= state->count) return;
    *state->selected = option;
    state->changed = state->owner;
    toolkit_dropdown_close(window);
}

static void option_text(toolkit_canvas_t *canvas, const toolkit_option_t *option, const toolkit_rectangle_t *row) {
    float label_height = toolkit_text_line_height(canvas, TEXT_SIZE), detail_height = option->detail ? toolkit_text_line_height(canvas, DETAIL_SIZE) : 0;
    float y = row->y + (row->height - label_height - detail_height) / 2;
    toolkit_draw_text(canvas, &(toolkit_text_t){ option->label, row->x + CONTROL_PADDING, y, TEXT_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    if (option->detail)
        toolkit_draw_text(canvas, &(toolkit_text_t){ option->detail, row->x + CONTROL_PADDING, y + label_height, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                     TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
}

static void option_draw(toolkit_canvas_t *canvas, int option, const toolkit_rectangle_t *row) {
    toolkit_window_t *window = canvas->window;
    toolkit_dropdown_state_t *state = &window->dropdown;
    const toolkit_option_t *options = state->options;
    int selected = *state->selected == option;
    uint32_t region = toolkit_region(canvas, &(toolkit_region_t){ *row, 0, NULL, 0 });
    toolkit_color_t fill = selected ? TOOLKIT_COLOR_ACCENT_TINT : (region & TOOLKIT_HOVERED) || state->highlighted == option ? TOOLKIT_COLOR_CARD_HOVER : 0;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *row, CONTROL_RADIUS, fill, NULL, 0, 0 });
    if (selected)
        toolkit_draw_box(canvas, &(toolkit_box_t){ { row->x, row->y + (row->height - MARKER_HEIGHT) / 2, MARKER_WIDTH, MARKER_HEIGHT }, MARKER_RADIUS,
                                                   TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    option_text(canvas, &options[option], row);
    if (region & TOOLKIT_ACTIVATED) option_choose(window, option);
}

/* Keeps the highlighted option inside the list after a key moved it, and the offset inside the options. */
static void scroll_settle(toolkit_dropdown_state_t *state, float row, float visible_height) {
    float step = row + OPTION_GAP, maximum = state->count * step - OPTION_GAP - visible_height;
    if (state->reveal) {
        float top = state->highlighted * step;
        if (top < state->scroll) state->scroll = top;
        if (top + row > state->scroll + visible_height) state->scroll = top + row - visible_height;
        state->reveal = 0;
    }
    if (state->scroll > maximum) state->scroll = maximum;
    if (state->scroll < 0) state->scroll = 0;
}

static toolkit_rectangle_t list_area(toolkit_canvas_t *canvas, const toolkit_dropdown_state_t *state, float row) {
    int visible = state->count < VISIBLE_OPTIONS ? state->count : VISIBLE_OPTIONS;
    float height = 2 * LIST_PADDING + visible * (row + OPTION_GAP) - OPTION_GAP;
    const toolkit_rectangle_t *anchor = &state->anchor;
    float y = anchor->y + anchor->height + LIST_GAP;
    if (y + height > toolkit_canvas_height(canvas)) y = anchor->y - LIST_GAP - height;
    return (toolkit_rectangle_t){ anchor->x, y > 0 ? y : 0, anchor->width, height };
}

/* Only the options inside the list are drawn: the first is found from the scroll offset, not by a scan. */
static void options_draw(toolkit_canvas_t *canvas, const toolkit_rectangle_t *rows, float row) {
    toolkit_dropdown_state_t *state = &canvas->window->dropdown;
    float step = row + OPTION_GAP;
    int first = (int)(state->scroll / step), last = (int)((state->scroll + rows->height) / step);
    for (int option = first; option <= last && option < state->count && state->owner != TOOLKIT_NO_REGION; option++)
        option_draw(canvas, option, &(toolkit_rectangle_t){ rows->x, rows->y + option * step - state->scroll, rows->width, row });
}

/* After the page: a transparent region over the window closes the list on an outside click, then the options on top. */
void toolkit_dropdown_list_draw(toolkit_canvas_t *canvas) {
    toolkit_window_t *window = canvas->window;
    toolkit_dropdown_state_t *state = &window->dropdown;
    if (state->owner == TOOLKIT_NO_REGION) return;
    if (!state->owner_drawn || state->count < 1) { toolkit_dropdown_close(window); return; }
    state->owner_drawn = 0;
    uint32_t outside = toolkit_region(canvas, &(toolkit_region_t){ { 0, 0, toolkit_canvas_width(canvas), toolkit_canvas_height(canvas) }, 0, NULL, 0 });
    if (outside & TOOLKIT_ACTIVATED) { toolkit_dropdown_close(window); return; }
    if (state->row_height <= 0) state->row_height = option_height(canvas, state);
    float row = state->row_height;
    toolkit_rectangle_t list = list_area(canvas, state, row);
    toolkit_draw_box(canvas, &(toolkit_box_t){ list, LIST_RADIUS, LIST_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    toolkit_rectangle_t rows = { list.x + LIST_PADDING, list.y + LIST_PADDING, list.width - 2 * LIST_PADDING, list.height - 2 * LIST_PADDING };
    toolkit_region(canvas, &(toolkit_region_t){ rows, 0, &state->scroll, 0 });
    scroll_settle(state, row, rows.height);
    toolkit_canvas_clip(canvas, &rows);
    options_draw(canvas, &rows, row);
    toolkit_canvas_clip(canvas, NULL);
}

/* While the list is open it takes every key: arrows, Home and End move, Enter and Space choose, Escape and Tab close. */
int toolkit_dropdown_key(toolkit_window_t *window, const toolkit_key_t *key) {
    toolkit_dropdown_state_t *state = &window->dropdown;
    if (state->owner == TOOLKIT_NO_REGION) return 0;
    int last = state->count - 1;
    switch (key->keysym) {
    case XKB_KEY_Escape: case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: toolkit_dropdown_close(window); break;
    case XKB_KEY_Up:   state->highlighted -= state->highlighted > 0; break;
    case XKB_KEY_Down: state->highlighted += state->highlighted < last; break;
    case XKB_KEY_Home: state->highlighted = 0; break;
    case XKB_KEY_End:  state->highlighted = last; break;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space: option_choose(window, state->highlighted); return 1;
    default: return 1;
    }
    state->reveal = 1;
    window->interaction.focus_visible = 1;
    return 1;
}
