/* distribution/desktop/toolkit/interaction.c — immediate-mode hit regions: hover, press, keyboard focus, activation, wheel, typed text. */
#include "toolkit_private.h"
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define FIRST_PRINTABLE 0x20
#define DELETE_CHARACTER 0x7F
#define DRAG_THRESHOLD   10.0f   /* a press that moves this far up or down scrolls (a finger on a touch screen) */
#define MOVED_AREA_FRESH 2   /* the moved area is offered in the frame it was recorded and the next one */
#define DOUBLE_CLICK_MILLISECONDS 500
#define DOUBLE_CLICK_DISTANCE     4.0f

void toolkit_interaction_reset(toolkit_interaction_t *interaction) {
    memset(interaction, 0, sizeof(*interaction));
    interaction->hovered = interaction->pressed = interaction->focused = TOOLKIT_NO_REGION;
    interaction->activated = interaction->scroll_target = interaction->drag_target = TOOLKIT_NO_REGION;
    interaction->secondary_pressed = interaction->secondary = interaction->last_click = TOOLKIT_NO_REGION;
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
    interaction->spoken_name[0] = 0;
}

/* A hover change repaints only the region left and the region entered (docs/desktop/compositor.md#damage). */
static void hover_change(toolkit_window_t *window, int hovered) {
    toolkit_interaction_t *interaction = &window->interaction;
    int changed[] = { interaction->hovered, hovered };
    for (int index = 0; index < 2; index++)
        if (changed[index] != TOOLKIT_NO_REGION && changed[index] < interaction->region_count)
            toolkit_window_damage(window, &interaction->regions[changed[index]].area);
    interaction->hovered = hovered;
}

void toolkit_interaction_frame_end(toolkit_window_t *window) {
    toolkit_interaction_t *interaction = &window->interaction;
    interaction->region_count = interaction->recording_count;
    interaction->activated = interaction->secondary = TOOLKIT_NO_REGION;
    interaction->double_click = 0;
    interaction->pending_text_length = interaction->pending_backspace = 0;
    interaction->pending_text[0] = 0;
    interaction->pending_scroll = 0;
    interaction->pending_step = 0;
    interaction->focus_requested = 0;
    if (interaction->focused >= interaction->region_count) interaction->focused = TOOLKIT_NO_REGION;
    int hovered = region_at(interaction, window->input.pointer_x, window->input.pointer_y, 0);
    if (interaction->activation_used || interaction->moved_area_frames == MOVED_AREA_FRESH) window->redraw_requested = 1;
    if (interaction->moved_area_frames > 0) interaction->moved_area_frames--;
    if (hovered != interaction->hovered) hover_change(window, hovered);
    toolkit_speech_focus_send(window);
    interaction->focus_moved = interaction->read_after_activation;
    interaction->read_after_activation = 0;
}

toolkit_rectangle_t toolkit_rectangle_intersection(const toolkit_rectangle_t *first, const toolkit_rectangle_t *second) {
    float left = first->x > second->x ? first->x : second->x, top = first->y > second->y ? first->y : second->y;
    float right = first->x + first->width < second->x + second->width ? first->x + first->width : second->x + second->width;
    float bottom = first->y + first->height < second->y + second->height ? first->y + first->height : second->y + second->height;
    return (toolkit_rectangle_t){ left, top, right > left ? right - left : 0, bottom > top ? bottom - top : 0 };
}

void toolkit_next(toolkit_canvas_t *canvas, const toolkit_next_t *next) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    interaction->next = *next;
    if (!next->name) return;
    snprintf(interaction->next_name, sizeof(interaction->next_name), "%s", next->name);
    interaction->next.name = interaction->next_name;
}

toolkit_next_t toolkit_next_take(toolkit_canvas_t *canvas) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    toolkit_next_t next = interaction->next;
    interaction->next = (toolkit_next_t){ 0 };
    return next;
}

static const char *const role_words[] = {
    [TOOLKIT_ROLE_BUTTON] = "button", [TOOLKIT_ROLE_CHECKBOX] = "check box", [TOOLKIT_ROLE_TOGGLE] = "toggle switch",
    [TOOLKIT_ROLE_RADIO] = "radio button", [TOOLKIT_ROLE_EDIT] = "edit", [TOOLKIT_ROLE_SLIDER] = "slider",
    [TOOLKIT_ROLE_COMBO_BOX] = "combo box", [TOOLKIT_ROLE_LIST_ITEM] = "list item", [TOOLKIT_ROLE_TAB] = "tab item",
    [TOOLKIT_ROLE_MENU_ITEM] = "menu item",
};

static void spoken_append(toolkit_interaction_t *interaction, const char *part) {
    if (!part || !*part) return;
    size_t length = strlen(interaction->spoken_name);
    snprintf(interaction->spoken_name + length, sizeof(interaction->spoken_name) - length, ", %s", part);
}

/* The focus moved here by keyboard: remember where (for scrolling) and what to read aloud: name, role, state. */
static void focused_region_recorded(toolkit_interaction_t *interaction, const toolkit_region_t *region, const toolkit_next_t *next, const char *state) {
    interaction->first_focus_open = 0;
    if (!interaction->focus_moved) return;
    interaction->focus_moved = 0;
    interaction->moved_area = region->area;
    interaction->moved_area_frames = MOVED_AREA_FRESH;
    if (!next->name) return;
    toolkit_role_t role = next->role == TOOLKIT_ROLE_NONE && (region->flags & TOOLKIT_REGION_MENU_ITEM) ? TOOLKIT_ROLE_MENU_ITEM : next->role;
    int checked = (region->flags & TOOLKIT_REGION_CHECKED) != 0;
    if (!state && checked) state = "selected";
    if (!state && role == TOOLKIT_ROLE_RADIO) state = "not selected";
    snprintf(interaction->spoken_name, sizeof(interaction->spoken_name), "%s", next->name);
    spoken_append(interaction, role_words[role]);
    spoken_append(interaction, state);
}

uint32_t toolkit_region(toolkit_canvas_t *canvas, const toolkit_region_t *region) {
    toolkit_next_t next = toolkit_next_take(canvas);
    return toolkit_region_with(canvas, region, &next, NULL);
}

uint32_t toolkit_region_with(toolkit_canvas_t *canvas, const toolkit_region_t *region, const toolkit_next_t *next, const char *spoken_state) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    int index = interaction->recording_count;
    if (index >= TOOLKIT_REGION_LIMIT) return 0;
    toolkit_rectangle_t area = canvas->clipped ? toolkit_rectangle_intersection(&region->area, &canvas->clip) : region->area;
    interaction->regions[index] = (toolkit_recorded_region_t){ area, region->flags, region->scroll_offset != NULL, region->group };
    interaction->recording_count++;
    if (region->flags & TOOLKIT_REGION_DISABLED) return 0;
    if (next->first_focus && interaction->first_focus_open && interaction->focused == TOOLKIT_NO_REGION) {
        interaction->focused = index;
        interaction->focus_initial = (region->flags & TOOLKIT_REGION_CHECKED) != 0;
    }
    if (interaction->focus_requested && (region->flags & TOOLKIT_REGION_FOCUSABLE)) {
        interaction->focused = index;
        interaction->focus_requested = interaction->focus_initial = 0;
    }
    if (index == interaction->focused) focused_region_recorded(interaction, region, next, spoken_state);
    uint32_t state = 0;
    if (index == interaction->hovered) state |= TOOLKIT_HOVERED;
    if (index == interaction->pressed && index == interaction->hovered) state |= TOOLKIT_PRESSED;
    if (index == interaction->pressed) state |= TOOLKIT_DRAGGED;
    if (index == interaction->focused && interaction->focus_visible) state |= TOOLKIT_FOCUSED;
    if (index == interaction->activated) {
        state |= TOOLKIT_ACTIVATED | (interaction->double_click ? TOOLKIT_DOUBLE : 0);
        interaction->activation_used = 1;
    }
    if (index == interaction->secondary) { state |= TOOLKIT_SECONDARY; interaction->activation_used = 1; }
    if (region->scroll_offset && index == interaction->scroll_target && interaction->pending_scroll != 0) {
        *region->scroll_offset += interaction->pending_scroll;
        interaction->pending_scroll = 0;
        interaction->activation_used = 1;
    }
    return state;
}

void toolkit_focus_reset(toolkit_canvas_t *canvas) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    interaction->focused = interaction->pressed = interaction->activated = TOOLKIT_NO_REGION;
    interaction->first_focus_open = 1;
    interaction->focus_moved = interaction->moved_area_frames = interaction->focus_initial = 0;
    toolkit_dropdown_close(canvas->window);
    toolkit_input_repeat_stop(canvas->window);   /* a held Enter must not go on through the next page */
}

int toolkit_focus_moved_area(toolkit_canvas_t *canvas, toolkit_rectangle_t *area) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    if (!interaction->moved_area_frames) return 0;
    interaction->moved_area_frames = 0;
    *area = interaction->moved_area;
    return 1;
}

int toolkit_region_last_step(toolkit_canvas_t *canvas) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    if (!toolkit_region_last_has_focus(canvas)) return 0;
    int step = interaction->pending_step;
    interaction->pending_step = 0;
    if (step) interaction->activation_used = 1;
    return step;
}

void toolkit_focus_next(toolkit_canvas_t *canvas) {
    canvas->window->interaction.focus_requested = 1;
}

void toolkit_modal_begin(toolkit_canvas_t *canvas) {
    toolkit_interaction_t *interaction = &canvas->window->interaction;
    for (int index = 0; index < interaction->recording_count; index++) interaction->regions[index].flags |= TOOLKIT_REGION_DISABLED;
    if (interaction->focused < interaction->recording_count) interaction->focused = TOOLKIT_NO_REGION;
    if (interaction->pressed < interaction->recording_count) interaction->pressed = TOOLKIT_NO_REGION;
    toolkit_region(canvas, &(toolkit_region_t){ { 0, 0, canvas->width, canvas->height }, 0, NULL, 0 });
}

int toolkit_region_last_has_focus(const toolkit_canvas_t *canvas) {
    const toolkit_interaction_t *interaction = &canvas->window->interaction;
    return interaction->focused != TOOLKIT_NO_REGION && interaction->focused == interaction->recording_count - 1;
}

/* A press inside a scrolled region that moves up or down scrolls it and presses nothing; returns 1 while it scrolls. */
static int pointer_drag(toolkit_window_t *window, float y) {
    toolkit_interaction_t *interaction = &window->interaction;
    if (interaction->drag_target == TOOLKIT_NO_REGION) return 0;
    float distance = y - interaction->drag_start_y;
    if (!interaction->drag_scrolling && (distance < 0 ? -distance : distance) < DRAG_THRESHOLD) return 0;
    if (!interaction->drag_scrolling) {
        interaction->drag_scrolling = 1;
        interaction->pressed = TOOLKIT_NO_REGION;
        interaction->drag_last_y = interaction->drag_start_y;
    }
    if (interaction->drag_target != interaction->scroll_target) interaction->pending_scroll = 0;
    interaction->scroll_target = interaction->drag_target;
    interaction->pending_scroll += interaction->drag_last_y - y;
    interaction->drag_last_y = y;
    window->redraw_requested = 1;
    return 1;
}

void toolkit_interaction_pointer_move(toolkit_window_t *window, float x, float y) {
    toolkit_interaction_t *interaction = &window->interaction;
    window->input.pointer_x = x;
    window->input.pointer_y = y;
    if (pointer_drag(window, y)) return;
    int hovered = region_at(interaction, x, y, 0);
    if (interaction->pressed != TOOLKIT_NO_REGION) window->redraw_requested = 1;   /* a slider follows the drag */
    if (hovered != interaction->hovered) hover_change(window, hovered);
}

/* A click activates the region; a second one on it soon after, near the first, is a double click. */
static void click_recorded(toolkit_window_t *window, int region) {
    toolkit_interaction_t *interaction = &window->interaction;
    uint32_t now = window->input.button_time;
    float x = window->input.pointer_x, y = window->input.pointer_y;
    float distance_x = x - interaction->last_click_x, distance_y = y - interaction->last_click_y;
    interaction->activated = region;
    interaction->double_click = region == interaction->last_click && now - interaction->last_click_time <= DOUBLE_CLICK_MILLISECONDS &&
                                distance_x * distance_x + distance_y * distance_y <= DOUBLE_CLICK_DISTANCE * DOUBLE_CLICK_DISTANCE;
    interaction->last_click = interaction->double_click ? TOOLKIT_NO_REGION : region;
    interaction->last_click_time = now;
    interaction->last_click_x = x;
    interaction->last_click_y = y;
}

void toolkit_interaction_pointer_button(toolkit_window_t *window, int pressed) {
    toolkit_interaction_t *interaction = &window->interaction;
    int hovered = interaction->hovered;
    if (hovered != TOOLKIT_NO_REGION && (interaction->regions[hovered].flags & TOOLKIT_REGION_DISABLED)) hovered = TOOLKIT_NO_REGION;
    interaction->drag_scrolling = 0;
    interaction->drag_target = pressed ? region_at(interaction, window->input.pointer_x, window->input.pointer_y, 1) : TOOLKIT_NO_REGION;
    interaction->drag_start_y = window->input.pointer_y;
    if (pressed) {
        interaction->pressed = hovered;
        interaction->focus_visible = interaction->focus_initial = 0;
        if (hovered != TOOLKIT_NO_REGION && (interaction->regions[hovered].flags & TOOLKIT_REGION_FOCUSABLE))
            interaction->focused = hovered;
    } else {
        if (hovered != TOOLKIT_NO_REGION && hovered == interaction->pressed) click_recorded(window, hovered);
        interaction->pressed = TOOLKIT_NO_REGION;
    }
    window->redraw_requested = 1;
}

void toolkit_interaction_secondary_button(toolkit_window_t *window, int pressed) {
    toolkit_interaction_t *interaction = &window->interaction;
    int hovered = interaction->hovered;
    if (hovered != TOOLKIT_NO_REGION && (interaction->regions[hovered].flags & TOOLKIT_REGION_DISABLED)) hovered = TOOLKIT_NO_REGION;
    if (pressed) { interaction->secondary_pressed = hovered; return; }
    if (hovered != TOOLKIT_NO_REGION && hovered == interaction->secondary_pressed) interaction->secondary = hovered;
    interaction->secondary_pressed = TOOLKIT_NO_REGION;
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

static int valid_group(int group) {
    return group > 0 && group < TOOLKIT_GROUP_LIMIT;
}

/* One bit per radio group that has a chosen member: Tab skips the group's other members. */
static uint32_t groups_with_choice(const toolkit_interaction_t *interaction) {
    uint32_t groups = 0;
    for (int index = 0; index < interaction->region_count; index++) {
        const toolkit_recorded_region_t *region = &interaction->regions[index];
        if ((region->flags & TOOLKIT_REGION_CHECKED) && valid_group(region->group)) groups |= 1u << region->group;
    }
    return groups;
}

static int tab_stop(const toolkit_recorded_region_t *region, uint32_t groups) {
    if ((region->flags & (TOOLKIT_REGION_FOCUSABLE | TOOLKIT_REGION_DISABLED)) != TOOLKIT_REGION_FOCUSABLE) return 0;
    return !valid_group(region->group) || (region->flags & TOOLKIT_REGION_CHECKED) || !(groups & (1u << region->group));
}

static void focus_move(toolkit_interaction_t *interaction, int step) {
    int count = interaction->region_count;
    int index = interaction->focused != TOOLKIT_NO_REGION ? interaction->focused : (step > 0 ? -1 : count);
    uint32_t groups = groups_with_choice(interaction);
    for (int tried = 0; tried < count; tried++) {
        index = (index + step + count) % count;
        if (!tab_stop(&interaction->regions[index], groups)) continue;
        interaction->focused = index;
        interaction->focus_moved = 1;
        interaction->focus_initial = 0;
        return;
    }
}

/* Arrow keys inside a radio group move the focus to the neighbouring member and choose it. */
static int group_move(toolkit_interaction_t *interaction, int step) {
    int focused = interaction->focused;
    if (focused == TOOLKIT_NO_REGION || !valid_group(interaction->regions[focused].group)) return 0;
    for (int index = focused + step; index >= 0 && index < interaction->region_count; index += step) {
        const toolkit_recorded_region_t *region = &interaction->regions[index];
        if (region->group != interaction->regions[focused].group || (region->flags & TOOLKIT_REGION_DISABLED)) continue;
        interaction->focused = index;
        if (!(region->flags & TOOLKIT_REGION_MENU_ITEM)) interaction->activated = index;
        interaction->focus_moved = 1;
        return 1;
    }
    return 1;
}

static int focused_takes_text(const toolkit_interaction_t *interaction) {
    return interaction->focused != TOOLKIT_NO_REGION && (interaction->regions[interaction->focused].flags & TOOLKIT_REGION_TEXT_INPUT);
}

int toolkit_window_typing(const toolkit_window_t *window) {
    return focused_takes_text(&window->interaction);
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

static int focused_adjust(toolkit_interaction_t *interaction, int step) {
    int focused = interaction->focused;
    if (focused == TOOLKIT_NO_REGION || !(interaction->regions[focused].flags & TOOLKIT_REGION_ADJUSTABLE)) return 0;
    interaction->pending_step = step;
    interaction->read_after_activation = 1;
    return 1;
}

static int default_key(toolkit_interaction_t *interaction, const toolkit_key_t *key) {
    switch (key->keysym) {
    case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab:
        focus_move(interaction, key->shift || key->keysym == XKB_KEY_ISO_Left_Tab ? -1 : 1);
        return 1;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space:
        if (interaction->focused == TOOLKIT_NO_REGION || focused_takes_text(interaction)) return 0;
        if (interaction->focus_initial && key->keysym != XKB_KEY_space) return 0;   /* Enter stays the page's default button */
        interaction->activated = interaction->focused;
        interaction->read_after_activation = 1;
        return 1;
    case XKB_KEY_Menu: case XKB_KEY_F10:
        if (interaction->focused == TOOLKIT_NO_REGION || (key->keysym == XKB_KEY_F10 && !key->shift)) return 0;
        interaction->secondary = interaction->focused;
        return 1;
    case XKB_KEY_Up: case XKB_KEY_Left:
        return focused_adjust(interaction, -1) || group_move(interaction, -1);
    case XKB_KEY_Down: case XKB_KEY_Right:
        return focused_adjust(interaction, 1) || group_move(interaction, 1);
    default:
        return 0;
    }
}

void toolkit_interaction_key(toolkit_window_t *window, const toolkit_key_t *key, const char *text) {
    toolkit_interaction_t *interaction = &window->interaction;
    const toolkit_window_handlers_t *handlers = &window->options.handlers;
    if (toolkit_dropdown_key(window, key)) { window->redraw_requested = 1; return; }
    int used = text_typed(interaction, key, text);
    if (!used && default_key(interaction, key)) { interaction->focus_visible = 1; used = 1; }
    if (!used && handlers->key) used = handlers->key(key, handlers->context);
    if (used) window->redraw_requested = 1;
}
