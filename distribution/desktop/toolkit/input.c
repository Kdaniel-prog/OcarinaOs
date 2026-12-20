/* distribution/desktop/toolkit/input.c — wl_seat pointer and keyboard, xkbcommon key translation, key repeat on a timerfd. */
#include "toolkit_private.h"
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define KEY_TEXT_SIZE         16
#define XKB_KEYCODE_OFFSET    8
#define REPEAT_BURST_LIMIT    8      /* a stalled client must not replay a long backlog */
#define MILLISECONDS_PER_SECOND 1000
#define NANOSECONDS_PER_MILLISECOND 1000000L
#define DEFAULT_REPEAT_DELAY  500
#define DEFAULT_REPEAT_RATE   25

static float logical(const toolkit_window_t *window, wl_fixed_t value) {
    return (float)wl_fixed_to_double(value) / window->scale;
}

static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
    toolkit_window_t *window = data;
    (void)pointer; (void)serial; (void)surface;
    toolkit_interaction_pointer_move(window, logical(window, x), logical(window, y));
}

static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface) {
    toolkit_window_t *window = data;
    (void)pointer; (void)serial; (void)surface;
    toolkit_interaction_pointer_move(window, -1, -1);
}

static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
    toolkit_window_t *window = data;
    (void)pointer; (void)time;
    toolkit_interaction_pointer_move(window, logical(window, x), logical(window, y));
}

static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
    toolkit_window_t *window = data;
    (void)pointer;
    int pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (pressed) { window->input.button_serial = serial; window->input.button_time = time; }
    if (button == BTN_LEFT) toolkit_interaction_pointer_button(window, pressed);
    else if (button == BTN_RIGHT) toolkit_interaction_secondary_button(window, pressed);
}

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis, wl_fixed_t value) {
    toolkit_window_t *window = data;
    (void)pointer; (void)time;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) toolkit_interaction_scroll(window, logical(window, value));
}

static void pointer_frame(void *data, struct wl_pointer *pointer) {
    (void)data; (void)pointer;   /* every event above is applied as it comes */
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t source) {
    (void)data; (void)pointer; (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis) {
    (void)data; (void)pointer; (void)time; (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t discrete) {
    (void)data; (void)pointer; (void)axis; (void)discrete;   /* the continuous axis value is used */
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion, .button = pointer_button, .axis = pointer_axis,
    .frame = pointer_frame, .axis_source = pointer_axis_source, .axis_stop = pointer_axis_stop, .axis_discrete = pointer_axis_discrete,
};

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int32_t descriptor, uint32_t size) {
    toolkit_input_t *input = &((toolkit_window_t *)data)->input;
    (void)keyboard;
    char *map = format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ? mmap(NULL, size, PROT_READ, MAP_PRIVATE, descriptor, 0) : MAP_FAILED;
    close(descriptor);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *keymap = xkb_keymap_new_from_buffer(input->context, map, size - 1, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!keymap) return;
    xkb_state_unref(input->state);
    xkb_keymap_unref(input->keymap);
    input->keymap = keymap;
    input->state = xkb_state_new(keymap);
    ((toolkit_window_t *)data)->redraw_requested = 1;   /* key labels drawn from the keymap change */
}

static void repeat_arm(toolkit_input_t *input, uint32_t key) {
    input->repeat_key = key;
    long interval = input->repeat_rate > 0 ? MILLISECONDS_PER_SECOND / input->repeat_rate : 0;
    struct itimerspec timer = {
        { interval / MILLISECONDS_PER_SECOND, (interval % MILLISECONDS_PER_SECOND) * NANOSECONDS_PER_MILLISECOND },
        { input->repeat_delay / MILLISECONDS_PER_SECOND, (input->repeat_delay % MILLISECONDS_PER_SECOND) * NANOSECONDS_PER_MILLISECOND },
    };
    if (key == 0 || interval == 0) timer = (struct itimerspec){ { 0, 0 }, { 0, 0 } };
    timerfd_settime(input->repeat_timer, 0, &timer, NULL);
}

static void keyboard_focus_changed(toolkit_window_t *window, int focused) {
    window->active = focused;
    window->redraw_requested = 1;
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface, struct wl_array *keys) {
    (void)keyboard; (void)serial; (void)surface; (void)keys;   /* keys already held do not type */
    keyboard_focus_changed(data, 1);
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface) {
    (void)keyboard; (void)serial; (void)surface;
    repeat_arm(&((toolkit_window_t *)data)->input, 0);
    keyboard_focus_changed(data, 0);
}

static int modifier_active(struct xkb_state *state, const char *name) {
    return state && xkb_state_mod_name_is_active(state, name, XKB_STATE_MODS_EFFECTIVE) > 0;
}

uint32_t toolkit_modifiers(const toolkit_canvas_t *canvas) {
    struct xkb_state *state = canvas->window->input.state;
    return (modifier_active(state, XKB_MOD_NAME_CTRL) ? TOOLKIT_MODIFIER_CONTROL : 0u) | (modifier_active(state, XKB_MOD_NAME_SHIFT) ? TOOLKIT_MODIFIER_SHIFT : 0u) |
           (modifier_active(state, XKB_MOD_NAME_ALT) ? TOOLKIT_MODIFIER_ALT : 0u);
}

static void key_deliver(toolkit_window_t *window, uint32_t key) {
    struct xkb_state *state = window->input.state;
    char text[KEY_TEXT_SIZE];
    xkb_state_key_get_utf8(state, key, text, sizeof(text));
    toolkit_key_t event = {
        xkb_state_key_get_one_sym(state, key),
        modifier_active(state, XKB_MOD_NAME_CTRL), modifier_active(state, XKB_MOD_NAME_ALT), modifier_active(state, XKB_MOD_NAME_SHIFT),
    };
    toolkit_interaction_key(window, &event, text);
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time, uint32_t code, uint32_t state) {
    toolkit_window_t *window = data;
    toolkit_input_t *input = &window->input;
    (void)keyboard; (void)serial; (void)time;
    if (!input->state) return;
    uint32_t key = code + XKB_KEYCODE_OFFSET;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (key == input->repeat_key) repeat_arm(input, 0);
        return;
    }
    input->last_key = code;
    key_deliver(window, key);
    repeat_arm(input, xkb_keymap_key_repeats(input->keymap, key) ? key : 0);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    toolkit_input_t *input = &((toolkit_window_t *)data)->input;
    (void)keyboard; (void)serial;
    if (input->state) xkb_state_update_mask(input->state, depressed, latched, locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay) {
    toolkit_input_t *input = &((toolkit_window_t *)data)->input;
    (void)keyboard;
    input->repeat_rate = rate;
    input->repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter, .leave = keyboard_leave, .key = keyboard_key,
    .modifiers = keyboard_modifiers, .repeat_info = keyboard_repeat_info,
};

void toolkit_input_repeat_stop(toolkit_window_t *window) {
    repeat_arm(&window->input, 0);
}

void toolkit_input_repeat(toolkit_window_t *window) {
    toolkit_input_t *input = &window->input;
    uint64_t expirations = 0;
    if (read(input->repeat_timer, &expirations, sizeof(expirations)) != (ssize_t)sizeof(expirations) || !input->repeat_key) return;
    if (expirations > REPEAT_BURST_LIMIT) expirations = REPEAT_BURST_LIMIT;
    while (expirations--) key_deliver(window, input->repeat_key);
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t capabilities) {
    toolkit_window_t *window = data;
    toolkit_input_t *input = &window->input;
    if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !input->pointer) {
        input->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(input->pointer, &pointer_listener, window);
    }
    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !input->keyboard) {
        input->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(input->keyboard, &keyboard_listener, window);
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = { .capabilities = seat_capabilities, .name = seat_name };

int toolkit_input_initialize(toolkit_window_t *window) {
    toolkit_input_t *input = &window->input;
    input->pointer_x = input->pointer_y = -1;
    input->repeat_delay = DEFAULT_REPEAT_DELAY;
    input->repeat_rate = DEFAULT_REPEAT_RATE;
    input->context = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    input->repeat_timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (!input->context || input->repeat_timer < 0) return -1;
    wl_seat_add_listener(window->seat, &seat_listener, window);
    return 0;
}

int toolkit_key_label(const toolkit_canvas_t *canvas, uint32_t code, char *text, int capacity) {
    const toolkit_input_t *input = &canvas->window->input;
    const xkb_keysym_t *symbols = NULL;
    text[0] = 0;
    if (!input->keymap || xkb_keymap_key_get_syms_by_level(input->keymap, code + XKB_KEYCODE_OFFSET, 0, 0, &symbols) < 1) return 0;
    if (xkb_keysym_to_utf8(symbols[0], text, (size_t)capacity) <= 0) text[0] = 0;
    return xkb_keysym_to_upper(symbols[0]) != xkb_keysym_to_lower(symbols[0]);
}

uint32_t toolkit_last_key(const toolkit_canvas_t *canvas) {
    return canvas->window->input.last_key;
}
