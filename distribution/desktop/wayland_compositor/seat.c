/* distribution/desktop/wayland_compositor/seat.c — wl_seat: evdev input, pointer and keyboard focus, the cursor. */
#include "compositor.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#define SEAT_VERSION          7
#define KEYMAP_PATH           "/usr/share/ocarina/keymaps/us.xkb"
#define INPUT_DIRECTORY       "/dev/input"
#define EVENTS_PER_READ       64
#define WHEEL_STEP            10.0     /* wl_pointer.axis units per wheel notch, like libinput */
#define KEY_REPEAT_RATE       25
#define KEY_REPEAT_DELAY      400
#define CURSOR_SIZE           32       /* the Windows default pointer size */
#define CURSOR_HOTSPOT_X      8        /* the arrow's tip in ic_fluent_cursor_24 at this size */
#define CURSOR_HOTSPOT_Y      3
#define CURSOR_FILL_COLOR     0xFFFFFFFFu
#define CURSOR_OUTLINE_COLOR  0xFF101010u

typedef struct {
    compositor_t *compositor;
    int           absolute;                 /* reports EV_ABS positions (a tablet or touch screen) */
    struct input_absinfo axis_x, axis_y;
    double        pending_x, pending_y;     /* relative motion until SYN_REPORT */
    int           position_changed;
} input_device_t;

static void resource_unlink(struct wl_resource *resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static int resource_belongs_to(struct wl_resource *resource, surface_t *surface) {
    return surface && wl_resource_get_client(resource) == wl_resource_get_client(surface->resource);
}

/* ── Cursor ────────────────────────────────────────────────────────────── */

static void seat_cursor_rectangle(compositor_t *compositor, pixman_box32_t *box) {
    seat_t *seat = &compositor->seat;
    int32_t width = CURSOR_SIZE, height = CURSOR_SIZE;
    if (seat->cursor_surface) { width = seat->cursor_surface->width; height = seat->cursor_surface->height; }
    box->x1 = (int32_t)seat->pointer_x - seat->cursor_hotspot_x;
    box->y1 = (int32_t)seat->pointer_y - seat->cursor_hotspot_y;
    box->x2 = box->x1 + width;
    box->y2 = box->y1 + height;
}

static void seat_damage_cursor(compositor_t *compositor) {
    pixman_box32_t box;
    seat_cursor_rectangle(compositor, &box);
    output_damage_rectangle(compositor, &box);
}

void seat_draw_cursor(compositor_t *compositor) {
    seat_t *seat = &compositor->seat;
    if (seat->cursor_hidden) return;
    pixman_box32_t box;
    seat_cursor_rectangle(compositor, &box);
    if (seat->cursor_surface) { surface_composite(seat->cursor_surface, compositor->output.screen, box.x1, box.y1); return; }
    pixman_image_composite32(PIXMAN_OP_OVER, compositor->default_cursor, NULL, compositor->output.screen, 0, 0, 0, 0,
                             box.x1, box.y1, CURSOR_SIZE, CURSOR_SIZE);
}

void seat_cursor_committed(compositor_t *compositor) {
    seat_damage_cursor(compositor);
}

/* The Fluent arrow: the filled icon in white under the outline icon in black. */
static pixman_image_t *default_cursor_create(icon_library_t *icons) {
    pixman_image_t *fill = icon_library_image(icons, &(icon_request_t){ "ic_fluent_cursor_24_filled", CURSOR_SIZE, CURSOR_FILL_COLOR });
    pixman_image_t *outline = icon_library_image(icons, &(icon_request_t){ "ic_fluent_cursor_24_regular", CURSOR_SIZE, CURSOR_OUTLINE_COLOR });
    pixman_image_t *image = fill && outline ? pixman_image_create_bits(PIXMAN_a8r8g8b8, CURSOR_SIZE, CURSOR_SIZE, NULL, 0) : NULL;
    if (!image) { fprintf(stderr, "[wayland] no pointer icon in " ICON_PACK_PATH "\n"); return NULL; }
    pixman_image_composite32(PIXMAN_OP_SRC, fill, NULL, image, 0, 0, 0, 0, 0, 0, CURSOR_SIZE, CURSOR_SIZE);
    pixman_image_composite32(PIXMAN_OP_OVER, outline, NULL, image, 0, 0, 0, 0, 0, 0, CURSOR_SIZE, CURSOR_SIZE);
    return image;
}

/* ── Pointer ───────────────────────────────────────────────────────────── */

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *resource, uint32_t serial,
                               struct wl_resource *surface_resource, int32_t hotspot_x, int32_t hotspot_y) {
    (void)client; (void)serial;
    compositor_t *compositor = wl_resource_get_user_data(resource);
    seat_t *seat = &compositor->seat;
    if (!resource_belongs_to(resource, seat->pointer_focus)) return;
    surface_t *surface = surface_resource ? surface_from_resource(surface_resource) : NULL;
    if (surface && surface->window) { wl_resource_post_error(resource, WL_POINTER_ERROR_ROLE, "the surface has a role"); return; }
    seat_damage_cursor(compositor);
    if (seat->cursor_surface) seat->cursor_surface->is_cursor = 0;
    seat->cursor_surface = surface;
    seat->cursor_hidden = surface == NULL;
    if (surface) surface->is_cursor = 1;
    seat->cursor_hotspot_x = surface ? hotspot_x : CURSOR_HOTSPOT_X;
    seat->cursor_hotspot_y = surface ? hotspot_y : CURSOR_HOTSPOT_Y;
    seat_damage_cursor(compositor);
}

static void resource_release(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_pointer_interface pointer_implementation = { pointer_set_cursor, resource_release };

/* The default arrow again, when the pointer leaves the client that set a cursor. */
static void seat_reset_cursor(compositor_t *compositor) {
    seat_t *seat = &compositor->seat;
    seat_damage_cursor(compositor);
    if (seat->cursor_surface) seat->cursor_surface->is_cursor = 0;
    seat->cursor_surface = NULL;
    seat->cursor_hidden = 0;
    seat->cursor_hotspot_x = CURSOR_HOTSPOT_X;
    seat->cursor_hotspot_y = CURSOR_HOTSPOT_Y;
    seat_damage_cursor(compositor);
}

static void pointer_send_frame(struct wl_resource *pointer) {
    if (wl_resource_get_version(pointer) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(pointer);
}

static void seat_set_pointer_focus(compositor_t *compositor, surface_t *surface, double local_x, double local_y) {
    seat_t *seat = &compositor->seat;
    if (seat->pointer_focus == surface) return;
    struct wl_resource *pointer;
    uint32_t serial = wl_display_next_serial(compositor->display);
    wl_resource_for_each(pointer, &seat->pointers)
        if (resource_belongs_to(pointer, seat->pointer_focus)) {
            wl_pointer_send_leave(pointer, serial, seat->pointer_focus->resource);
            pointer_send_frame(pointer);
        }
    seat->pointer_focus = surface;
    seat_reset_cursor(compositor);
    wl_resource_for_each(pointer, &seat->pointers)
        if (resource_belongs_to(pointer, surface)) {
            wl_pointer_send_enter(pointer, serial, surface->resource, wl_fixed_from_double(local_x), wl_fixed_from_double(local_y));
            pointer_send_frame(pointer);
        }
}

static void seat_pointer_moved(compositor_t *compositor, double x, double y) {
    seat_t *seat = &compositor->seat;
    output_t *output = &compositor->output;
    double previous_x = seat->pointer_x, previous_y = seat->pointer_y;
    seat_damage_cursor(compositor);
    seat->pointer_x = x < 0 ? 0 : x > output->width - 1 ? output->width - 1 : x;
    seat->pointer_y = y < 0 ? 0 : y > output->height - 1 ? output->height - 1 : y;
    seat_damage_cursor(compositor);
    if (seat->moving_window) {
        window_damage(seat->moving_window);
        seat->moving_window->x += (int32_t)(seat->pointer_x - previous_x);
        seat->moving_window->y += (int32_t)(seat->pointer_y - previous_y);
        window_damage(seat->moving_window);
        return;
    }
    position_t local = { 0, 0 };
    window_t *window = window_at(compositor, (position_t){ seat->pointer_x, seat->pointer_y }, &local);
    seat_set_pointer_focus(compositor, window ? window->surface : NULL, local.x, local.y);
    if (!window) return;
    struct wl_resource *pointer;
    wl_resource_for_each(pointer, &seat->pointers)
        if (resource_belongs_to(pointer, seat->pointer_focus)) {
            wl_pointer_send_motion(pointer, compositor_time_milliseconds(), wl_fixed_from_double(local.x), wl_fixed_from_double(local.y));
            pointer_send_frame(pointer);
        }
}

static void seat_pointer_button(compositor_t *compositor, uint32_t button, int pressed) {
    seat_t *seat = &compositor->seat;
    if (pressed) seat->buttons_down++;
    else if (seat->buttons_down) seat->buttons_down--;
    if (!pressed && !seat->buttons_down) seat->moving_window = NULL;
    if (pressed && seat->pointer_focus && seat->pointer_focus->window) seat_focus_window(compositor, seat->pointer_focus->window);
    uint32_t serial = wl_display_next_serial(compositor->display);
    struct wl_resource *pointer;
    wl_resource_for_each(pointer, &seat->pointers)
        if (resource_belongs_to(pointer, seat->pointer_focus)) {
            wl_pointer_send_button(pointer, serial, compositor_time_milliseconds(), button,
                                   pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
            pointer_send_frame(pointer);
        }
}

static void seat_pointer_wheel(compositor_t *compositor, int32_t notches) {
    seat_t *seat = &compositor->seat;
    struct wl_resource *pointer;
    wl_resource_for_each(pointer, &seat->pointers)
        if (resource_belongs_to(pointer, seat->pointer_focus)) {
            wl_pointer_send_axis(pointer, compositor_time_milliseconds(), WL_POINTER_AXIS_VERTICAL_SCROLL,
                                 wl_fixed_from_double(-notches * WHEEL_STEP));
            pointer_send_frame(pointer);
        }
}

void seat_begin_move(compositor_t *compositor, window_t *window) {
    if (compositor->seat.buttons_down) compositor->seat.moving_window = window;
}

/* ── Keyboard ──────────────────────────────────────────────────────────── */

static const struct wl_keyboard_interface keyboard_implementation = { resource_release };

static void keyboard_send_modifiers(seat_t *seat, struct wl_resource *keyboard, uint32_t serial) {
    wl_keyboard_send_modifiers(keyboard, serial,
                               xkb_state_serialize_mods(seat->xkb_state, XKB_STATE_MODS_DEPRESSED),
                               xkb_state_serialize_mods(seat->xkb_state, XKB_STATE_MODS_LATCHED),
                               xkb_state_serialize_mods(seat->xkb_state, XKB_STATE_MODS_LOCKED),
                               xkb_state_serialize_layout(seat->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE));
}

static void keyboard_send_enter(seat_t *seat, struct wl_resource *keyboard, uint32_t serial) {
    struct wl_array keys;
    wl_array_init(&keys);
    wl_keyboard_send_enter(keyboard, serial, seat->keyboard_focus->resource, &keys);
    wl_array_release(&keys);
    keyboard_send_modifiers(seat, keyboard, serial);
}

void seat_focus_window(compositor_t *compositor, window_t *window) {
    seat_t *seat = &compositor->seat;
    surface_t *surface = window ? window->surface : NULL;
    if (window) window_raise(window);
    if (seat->keyboard_focus == surface) return;
    uint32_t serial = wl_display_next_serial(compositor->display);
    struct wl_resource *keyboard;
    if (seat->keyboard_focus) {
        wl_resource_for_each(keyboard, &seat->keyboards)
            if (resource_belongs_to(keyboard, seat->keyboard_focus)) wl_keyboard_send_leave(keyboard, serial, seat->keyboard_focus->resource);
        if (seat->keyboard_focus->window) window_send_configure(seat->keyboard_focus->window, 0);
    }
    seat->keyboard_focus = surface;
    if (!surface) return;
    wl_resource_for_each(keyboard, &seat->keyboards)
        if (resource_belongs_to(keyboard, surface)) keyboard_send_enter(seat, keyboard, serial);
    window_send_configure(window, 1);
}

static void seat_key(compositor_t *compositor, uint32_t key, int pressed) {
    seat_t *seat = &compositor->seat;
    enum xkb_state_component changed = xkb_state_update_key(seat->xkb_state, key + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    uint32_t serial = wl_display_next_serial(compositor->display);
    struct wl_resource *keyboard;
    wl_resource_for_each(keyboard, &seat->keyboards) {
        if (!resource_belongs_to(keyboard, seat->keyboard_focus)) continue;
        wl_keyboard_send_key(keyboard, serial, compositor_time_milliseconds(), key,
                             pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
        if (changed) keyboard_send_modifiers(seat, keyboard, serial);
    }
}

static int keymap_load(seat_t *seat) {
    seat->xkb_context = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    FILE *file = seat->xkb_context ? fopen(KEYMAP_PATH, "re") : NULL;
    if (!file) { fprintf(stderr, "[wayland] no keymap at " KEYMAP_PATH "\n"); return -1; }
    seat->keymap = xkb_keymap_new_from_file(seat->xkb_context, file, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    fclose(file);
    seat->xkb_state = seat->keymap ? xkb_state_new(seat->keymap) : NULL;
    char *text = seat->xkb_state ? xkb_keymap_get_as_string(seat->keymap, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    if (!text) return -1;
    seat->keymap_size = (uint32_t)strlen(text) + 1;
    seat->keymap_file = memfd_create("ocarina-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    int written = seat->keymap_file >= 0 && write(seat->keymap_file, text, seat->keymap_size) == (ssize_t)seat->keymap_size;
    free(text);
    if (!written) return -1;
    fcntl(seat->keymap_file, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    return 0;
}

/* ── wl_seat ───────────────────────────────────────────────────────────── */

static void seat_get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    compositor_t *compositor = wl_resource_get_user_data(resource);
    struct wl_resource *pointer = wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(resource), identifier);
    if (!pointer) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(pointer, &pointer_implementation, compositor, resource_unlink);
    wl_list_insert(&compositor->seat.pointers, wl_resource_get_link(pointer));
}

static void seat_get_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    compositor_t *compositor = wl_resource_get_user_data(resource);
    seat_t *seat = &compositor->seat;
    struct wl_resource *keyboard = wl_resource_create(client, &wl_keyboard_interface, wl_resource_get_version(resource), identifier);
    if (!keyboard) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(keyboard, &keyboard_implementation, compositor, resource_unlink);
    wl_list_insert(&seat->keyboards, wl_resource_get_link(keyboard));
    wl_keyboard_send_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, seat->keymap_file, seat->keymap_size);
    if (wl_resource_get_version(keyboard) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info(keyboard, KEY_REPEAT_RATE, KEY_REPEAT_DELAY);
    if (resource_belongs_to(keyboard, seat->keyboard_focus))
        keyboard_send_enter(seat, keyboard, wl_display_next_serial(compositor->display));
}

static void seat_get_touch(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    (void)client; (void)identifier;
    wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY, "no touch screen");
}

static const struct wl_seat_interface seat_implementation = { seat_get_pointer, seat_get_keyboard, seat_get_touch, resource_release };

static void seat_bind(struct wl_client *client, void *data, uint32_t version, uint32_t identifier) {
    struct wl_resource *resource = wl_resource_create(client, &wl_seat_interface, (int)version, identifier);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &seat_implementation, data, NULL);
    wl_seat_send_capabilities(resource, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (version >= WL_SEAT_NAME_SINCE_VERSION) wl_seat_send_name(resource, "seat0");
}

void seat_surface_destroyed(compositor_t *compositor, surface_t *surface) {
    seat_t *seat = &compositor->seat;
    if (seat->cursor_surface == surface) { seat_damage_cursor(compositor); seat->cursor_surface = NULL; seat->cursor_hidden = 1; }
    if (seat->pointer_focus == surface) seat->pointer_focus = NULL;
    if (seat->keyboard_focus == surface) seat->keyboard_focus = NULL;
}

/* The window left the screen: drop its grabs and give the keyboard to the next window. */
void seat_window_unmapped(compositor_t *compositor, window_t *window) {
    seat_t *seat = &compositor->seat;
    if (seat->moving_window == window) seat->moving_window = NULL;
    if (seat->pointer_focus == window->surface) seat_set_pointer_focus(compositor, NULL, 0, 0);
    if (seat->keyboard_focus != window->surface) return;
    seat->keyboard_focus = NULL;
    window_t *next;
    wl_list_for_each(next, &compositor->windows, link)
        if (next != window && next->mapped) { seat_focus_window(compositor, next); return; }
}

/* ── evdev devices ─────────────────────────────────────────────────────── */

static double axis_scale(const struct input_absinfo *axis, int32_t value, uint32_t size) {
    int32_t range = axis->maximum - axis->minimum;
    return range > 0 ? (double)(value - axis->minimum) * (size - 1) / range : value;
}

static void input_event_handle(input_device_t *device, const struct input_event *event) {
    compositor_t *compositor = device->compositor;
    seat_t *seat = &compositor->seat;
    if (event->type == EV_REL && event->code == REL_X) { device->pending_x += event->value; device->position_changed = 1; }
    else if (event->type == EV_REL && event->code == REL_Y) { device->pending_y += event->value; device->position_changed = 1; }
    else if (event->type == EV_REL && event->code == REL_WHEEL) seat_pointer_wheel(compositor, event->value);
    else if (event->type == EV_ABS && event->code == ABS_X) {
        device->pending_x = axis_scale(&device->axis_x, event->value, compositor->output.width) - seat->pointer_x;
        device->position_changed = 1;
    } else if (event->type == EV_ABS && event->code == ABS_Y) {
        device->pending_y = axis_scale(&device->axis_y, event->value, compositor->output.height) - seat->pointer_y;
        device->position_changed = 1;
    } else if (event->type == EV_KEY && event->value != 2) {
        if (event->code >= BTN_MOUSE && event->code < BTN_JOYSTICK) seat_pointer_button(compositor, event->code, event->value);
        else if (event->code < BTN_MISC) seat_key(compositor, event->code, event->value);
    } else if (event->type == EV_SYN && event->code == SYN_REPORT && device->position_changed) {
        seat_pointer_moved(compositor, seat->pointer_x + device->pending_x, seat->pointer_y + device->pending_y);
        device->pending_x = device->pending_y = 0;
        device->position_changed = 0;
    }
}

static int input_device_readable(int descriptor, uint32_t mask, void *data) {
    input_device_t *device = data;
    (void)mask;
    struct input_event events[EVENTS_PER_READ];
    ssize_t length;
    while ((length = read(descriptor, events, sizeof(events))) > 0)
        for (size_t index = 0; index < (size_t)length / sizeof(events[0]); index++) input_event_handle(device, &events[index]);
    return 0;
}

#define BITS_PER_LONG (8 * sizeof(unsigned long))

static int bit_set(const unsigned long *bits, unsigned bit) {
    return (bits[bit / BITS_PER_LONG] >> (bit % BITS_PER_LONG)) & 1;
}

/* Keyboards and pointers only: the power button and the lid switch stay with the kernel, which acts when nobody reads them. */
static int input_device_wanted(int descriptor) {
    unsigned long types[1] = { 0 }, keys[KEY_CNT / BITS_PER_LONG + 1] = { 0 };
    if (ioctl(descriptor, EVIOCGBIT(0, sizeof(types)), types) < 0) return 1;
    if (bit_set(types, EV_REL) || bit_set(types, EV_ABS)) return 1;
    return bit_set(types, EV_KEY) && ioctl(descriptor, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0 && bit_set(keys, KEY_A);
}

static void input_device_open(compositor_t *compositor, const char *name) {
    char path[sizeof(INPUT_DIRECTORY) + sizeof(((struct dirent *)0)->d_name)];
    snprintf(path, sizeof(path), INPUT_DIRECTORY "/%s", name);
    int descriptor = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (descriptor >= 0 && !input_device_wanted(descriptor)) { close(descriptor); return; }
    input_device_t *device = descriptor >= 0 ? calloc(1, sizeof(*device)) : NULL;
    if (!device) { if (descriptor >= 0) close(descriptor); return; }
    device->compositor = compositor;
    device->absolute = ioctl(descriptor, EVIOCGABS(ABS_X), &device->axis_x) == 0 && ioctl(descriptor, EVIOCGABS(ABS_Y), &device->axis_y) == 0;
    wl_event_loop_add_fd(compositor->loop, descriptor, WL_EVENT_READABLE, input_device_readable, device);
    fprintf(stderr, "[wayland] input %s%s\n", path, device->absolute ? " (absolute)" : "");
}

/* Every keyboard and pointer in /dev/input: events are handled by type, so mice and tablets need no sorting. */
static void input_devices_open(compositor_t *compositor) {
    DIR *directory = opendir(INPUT_DIRECTORY);
    if (!directory) return;
    struct dirent *entry;
    while ((entry = readdir(directory)))
        if (strncmp(entry->d_name, "event", 5) == 0) input_device_open(compositor, entry->d_name);
    closedir(directory);
}

int seat_initialize(compositor_t *compositor) {
    seat_t *seat = &compositor->seat;
    wl_list_init(&seat->pointers);
    wl_list_init(&seat->keyboards);
    seat->pointer_x = compositor->output.width / 2.0;
    seat->pointer_y = compositor->output.height / 2.0;
    seat->cursor_hotspot_x = CURSOR_HOTSPOT_X;
    seat->cursor_hotspot_y = CURSOR_HOTSPOT_Y;
    compositor->icons = icon_library_open(ICON_PACK_PATH);
    compositor->default_cursor = default_cursor_create(compositor->icons);
    if (!compositor->default_cursor || keymap_load(seat) < 0) return -1;
    input_devices_open(compositor);
    return wl_global_create(compositor->display, &wl_seat_interface, SEAT_VERSION, compositor, seat_bind) ? 0 : -1;
}
