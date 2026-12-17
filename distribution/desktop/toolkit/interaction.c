/* distribution/desktop/toolkit/interaction.c — immediate-mode hit regions: hover, press, keyboard focus, activation, wheel, typed text. */
#include "toolkit_private.h"
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define FIRST_PRINTABLE 0x20
#define DELETE_CHARACTER 0x7F

void toolkit_interaction_reset(toolkit_interaction_t *interaction) {
    memset(interaction, 0, sizeof(*interaction));
    interaction->hovered = interaction->pressed = interaction->focused = TOOLKIT_NO_REGION;
    interaction->activated = interaction->scroll_target = TOOLKIT_NO_REGION;
}

static int rectangle_contains(const toolkit_rectangle_t *area, float x, float y) {
    return x >= area->x && y >= area->y && x < area->x + area->width && y < area->y + area->height;
}

/* Later regions are drawn on top, so the scan runs backwards; at most TOOLKIT_REGION_LIMIT entries. */
static int region_at(const toolkit_interaction_t *interaction, float x, float y, int scrollable_only) {
    for (int index = interaction->region_count - 1; index >= 0; index--) {
        const toolkit_recorded_region_t *region = &interaction->regions[index];
        if ((!scrollable_only || region->scrollable) && rectangle_contains(&region->area, x, y)) return index;
    }
    return TOOLKIT_NO_REGION;
}

void toolkit_interaction_frame_begin(toolkit_interaction_t *interaction) {
    interaction->recording_count = 0;
    interaction->activation_used = 0;
}

void toolkit_interaction_frame_end(toolkit_window_t *window) {
    toolkit_interaction_t *interaction = &window->interaction;
    interaction->region_count = interaction->recording_count;
    interaction->activated = TOOLKIT_NO_REGION;
    interaction->pending_text_length = interaction->pending_backspace = 0;
    interaction->pending_text[0] = 0;
    interaction->pending_scroll = 0;
    if (interaction->focused >= interaction->region_count) interaction->focused = TOOLKIT_NO_REGION;
    int hovered = region_at(interaction, window->input.pointer_x, window->input.pointer_y, 0);
    if (hovered != interaction->hovered || interaction->activation_used) window->redraw_requested = 1;
    interaction->hovered = hovered;
}

uint32_t toolkit_region(toolkit_canvas_t *canvas, const toolkit_region_t *region) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    int index = interaction->recording_count;
    if (index >= TOOLKIT_REGION_LIMIT) return 0;
    interaction->regions[index] = (toolkit_recorded_region_t){ region->area, region->flags, region->scroll_offset != NULL };
    interaction->recording_count++;
    uint32_t state = 0;
    if (index == interaction->hovered) state |= TOOLKIT_HOVERED;
    if (index == interaction->pressed && index == interaction->hovered) state |= TOOLKIT_PRESSED;
    if (index == interaction->focused && interaction->focus_visible) state |= TOOLKIT_FOCUSED;
    if (index == interaction->activated) { state |= TOOLKIT_ACTIVATED; interaction->activation_used = 1; }
    if (region->scroll_offset && index == interaction->scroll_target && interaction->pending_scroll != 0) {
        *region->scroll_offset += interaction->pending_scroll;
        interaction->pending_scroll = 0;
        interaction->activation_used = 1;
    }
    return state;
}

int toolkit_region_last_has_focus(const toolkit_canvas_t *canvas) {
    const toolkit_interaction_t *interaction = &canvas->window->interaction;
    return interaction->focused != TOOLKIT_NO_REGION && interaction->focused == interaction->recording_count - 1;
}

void toolkit_interaction_pointer_move(toolkit_window_t *window, float x, float y) {
    toolkit_interaction_t *interaction = &window->interaction;
    window->input.pointer_x = x;
    window->input.pointer_y = y;
    int hovered = region_at(interaction, x, y, 0);
    if (hovered == interaction->hovered) return;
    interaction->hovered = hovered;
    window->redraw_requested = 1;
}

void toolkit_interaction_pointer_button(toolkit_window_t *window, int pressed) {
    toolkit_interaction_t *interaction = &window->interaction;
    int hovered = interaction->hovered;
    if (pressed) {
        interaction->pressed = hovered;
        interaction->focus_visible = 0;
        if (hovered != TOOLKIT_NO_REGION && (interaction->regions[hovered].flags & TOOLKIT_REGION_FOCUSABLE))
            interaction->focused = hovered;
    } else {
        if (hovered != TOOLKIT_NO_REGION && hovered == interaction->pressed) interaction->activated = hovered;
        interaction->pressed = TOOLKIT_NO_REGION;
    }
    window->redraw_requested = 1;
}

void toolkit_interaction_scroll(toolkit_window_t *window, float delta) {
    toolkit_interaction_t *interaction = &window->interaction;
    int target = region_at(interaction, window->input.pointer_x, window->input.pointer_y, 1);
    if (target == TOOLKIT_NO_REGION) return;
    if (target != interaction->scroll_target) interaction->pending_scroll = 0;
    interaction->scroll_target = target;
    interaction->pending_scroll += delta;
    window->redraw_requested = 1;
}

static void focus_move(toolkit_interaction_t *interaction, int step) {
    int count = interaction->region_count;
    int index = interaction->focused != TOOLKIT_NO_REGION ? interaction->focused : (step > 0 ? -1 : count);
    for (int tried = 0; tried < count; tried++) {
        index = (index + step + count) % count;
        if (interaction->regions[index].flags & TOOLKIT_REGION_FOCUSABLE) { interaction->focused = index; return; }
    }
}

static int focused_takes_text(const toolkit_interaction_t *interaction) {
    return interaction->focused != TOOLKIT_NO_REGION && (interaction->regions[interaction->focused].flags & TOOLKIT_REGION_TEXT_INPUT);
}

static int text_typed(toolkit_interaction_t *interaction, const toolkit_key_t *key, const char *text) {
    if (!focused_takes_text(interaction) || key->control || key->alt) return 0;
    if (key->keysym == XKB_KEY_BackSpace) { interaction->pending_backspace++; return 1; }
    size_t length = strlen(text);
    if (length == 0 || (unsigned char)text[0] < FIRST_PRINTABLE || text[0] == DELETE_CHARACTER) return 0;
    if (interaction->pending_text_length + (int)length >= TOOLKIT_PENDING_TEXT) return 1;
    memcpy(interaction->pending_text + interaction->pending_text_length, text, length + 1);
    interaction->pending_text_length += (int)length;
    return 1;
}

static int default_key(toolkit_interaction_t *interaction, const toolkit_key_t *key) {
    switch (key->keysym) {
    case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab:
        focus_move(interaction, key->shift || key->keysym == XKB_KEY_ISO_Left_Tab ? -1 : 1);
        return 1;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space:
        if (interaction->focused == TOOLKIT_NO_REGION || focused_takes_text(interaction)) return 0;
        interaction->activated = interaction->focused;
        return 1;
    default:
        return 0;
    }
}

void toolkit_interaction_key(toolkit_window_t *window, const toolkit_key_t *key, const char *text) {
    toolkit_interaction_t *interaction = &window->interaction;
    const toolkit_window_handlers_t *handlers = &window->options.handlers;
    int used = text_typed(interaction, key, text);
    if (!used && default_key(interaction, key)) { interaction->focus_visible = 1; used = 1; }
    if (!used && handlers->key) used = handlers->key(key, handlers->context);
    if (used) window->redraw_requested = 1;
}
