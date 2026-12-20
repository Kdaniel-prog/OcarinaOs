/* distribution/desktop/wayland_compositor/keyboard_layout/keyboard_layout.c — keyboard layouts from /etc/ocarina/keyboard.conf, switched live and with Win+Space (docs/desktop/compositor.md#keyboard-layouts). */
#include "compositor.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define CONFIG_DIRECTORY     "/etc/ocarina"
#define CONFIG_NAME          "keyboard.conf"
#define KEYMAP_DIRECTORY     "/usr/share/ocarina/keymaps"
#define DEFAULT_LAYOUT       "us"
#define LINE_CAPACITY        256
#define PATH_CAPACITY        128
#define KEYMAP_READ_STEP     (64 * 1024)   /* a compiled keymap is about 64 KiB */
#define KEYMAP_SIZE_LIMIT    (1024 * 1024)
#define NOTIFY_BUFFER        4096
#define ACTIVE_DIRECTORY     "/run/ocarina"
#define ACTIVE_FILE          ACTIVE_DIRECTORY "/keyboard-layout"
#define ACTIVE_FILE_NEW      ACTIVE_FILE ".new"

typedef struct {
    char names[KEYBOARD_LAYOUT_LIMIT][KEYBOARD_LAYOUT_NAME];
    int  count;
} layout_names_t;

/* Names become file names, so only what xkeyboard-config uses is accepted. */
static int name_valid(const char *name) {
    if (!name[0]) return 0;
    for (; *name; name++)
        if (!((*name >= 'a' && *name <= 'z') || (*name >= '0' && *name <= '9') || *name == '_' || *name == '-')) return 0;
    return 1;
}

/* "layout=hu,us" and "variant=,101_qwerty_comma_dead": comma lists like XKBLAYOUT in Debian's /etc/default/keyboard. */
static void config_values(char layouts[LINE_CAPACITY], char variants[LINE_CAPACITY]) {
    snprintf(layouts, LINE_CAPACITY, DEFAULT_LAYOUT);
    variants[0] = 0;
    FILE *file = fopen(CONFIG_DIRECTORY "/" CONFIG_NAME, "re");
    if (!file) return;
    char line[LINE_CAPACITY];
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\n")] = 0;
        if (strncmp(line, "layout=", 7) == 0) snprintf(layouts, LINE_CAPACITY, "%s", line + 7);
        else if (strncmp(line, "variant=", 8) == 0) snprintf(variants, LINE_CAPACITY, "%s", line + 8);
    }
    fclose(file);
}

static layout_names_t config_read(void) {
    char layouts[LINE_CAPACITY], variants[LINE_CAPACITY];
    config_values(layouts, variants);
    layout_names_t result = { .count = 0 };
    char *layout_cursor = layouts, *variant_cursor = variants;
    while (result.count < KEYBOARD_LAYOUT_LIMIT && layout_cursor) {
        char *layout = strsep(&layout_cursor, ","), *variant = variant_cursor ? strsep(&variant_cursor, ",") : "";
        char *name = result.names[result.count];
        snprintf(name, KEYBOARD_LAYOUT_NAME, variant[0] ? "%s-%s" : "%s", layout, variant);
        if (name_valid(name)) result.count++;
    }
    if (result.count == 0) { snprintf(result.names[0], KEYBOARD_LAYOUT_NAME, DEFAULT_LAYOUT); result.count = 1; }
    return result;
}

/* The gzip-compressed keymap text (tools/compile_keymap.c); the caller frees it. */
static char *keymap_text_read(const char *name, size_t *length) {
    char path[PATH_CAPACITY];
    snprintf(path, sizeof(path), KEYMAP_DIRECTORY "/%s.xkb.gz", name);
    gzFile file = gzopen(path, "rb");
    if (!file) return NULL;
    char *text = NULL;
    size_t size = 0;
    for (int read_length = 1; read_length > 0 && size < KEYMAP_SIZE_LIMIT; size += (size_t)read_length) {
        char *grown = realloc(text, size + KEYMAP_READ_STEP + 1);
        if (!grown) { free(text); gzclose(file); return NULL; }
        text = grown;
        read_length = gzread(file, text + size, KEYMAP_READ_STEP);
        if (read_length < 0) read_length = 0;
    }
    gzclose(file);
    text[size] = 0;
    *length = size;
    return text;
}

/* The text the clients get, in a sealed memfd, so they can map it but nobody can change it. */
static int keymap_file_create(const char *text, size_t length) {
    int file = memfd_create("ocarina-keymap", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (file < 0) return -1;
    if (write(file, text, length + 1) != (ssize_t)(length + 1)) { close(file); return -1; }
    fcntl(file, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    return file;
}

static int layout_load(seat_t *seat, const char *name, keyboard_layout_t *layout) {
    size_t length = 0;
    char *text = keymap_text_read(name, &length);
    if (!text) { fprintf(stderr, "[wayland] no keymap " KEYMAP_DIRECTORY "/%s.xkb.gz\n", name); return -1; }
    struct xkb_keymap *keymap = xkb_keymap_new_from_buffer(seat->xkb_context, text, length, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    int file = keymap ? keymap_file_create(text, length) : -1;
    free(text);
    if (file < 0) { xkb_keymap_unref(keymap); return -1; }
    *layout = (keyboard_layout_t){ .keymap = keymap, .file = file, .size = (uint32_t)length + 1 };
    snprintf(layout->name, sizeof(layout->name), "%s", name);
    return 0;
}

static void layout_release(keyboard_layout_t *layout) {
    xkb_keymap_unref(layout->keymap);
    if (layout->file >= 0) close(layout->file);
    *layout = (keyboard_layout_t){ .file = -1 };
}

void keyboard_send_keymap(seat_t *seat, struct wl_resource *keyboard) {
    const keyboard_layout_t *layout = &seat->layouts[seat->active_layout];
    wl_keyboard_send_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, layout->file, layout->size);
}

void keyboard_send_modifiers(seat_t *seat, struct wl_resource *keyboard, uint32_t serial) {
    wl_keyboard_send_modifiers(keyboard, serial,
                               xkb_state_serialize_mods(seat->xkb_state, XKB_STATE_MODS_DEPRESSED),
                               xkb_state_serialize_mods(seat->xkb_state, XKB_STATE_MODS_LATCHED),
                               xkb_state_serialize_mods(seat->xkb_state, XKB_STATE_MODS_LOCKED),
                               xkb_state_serialize_layout(seat->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE));
}

/* The taskbar shows the active layout from this file (docs/desktop/shell.md#tray); written beside and renamed over. */
static void active_layout_publish(const char *name) {
    if (mkdir(ACTIVE_DIRECTORY, 0755) < 0 && errno != EEXIST) return;
    FILE *file = fopen(ACTIVE_FILE_NEW, "we");
    if (!file) return;
    int written = fprintf(file, "%s\n", name) > 0;
    if (fclose(file) == 0 && written) rename(ACTIVE_FILE_NEW, ACTIVE_FILE);
}

/* A new active keymap: a fresh state, and every client gets the keymap (wl_keyboard.keymap may come at any time). */
static void layout_activate(compositor_t *compositor, int index) {
    seat_t *seat = &compositor->seat;
    struct xkb_state *state = xkb_state_new(seat->layouts[index].keymap);
    if (!state) return;
    xkb_state_unref(seat->xkb_state);
    seat->xkb_state = state;
    seat->active_layout = index;
    active_layout_publish(seat->layouts[index].name);
    uint32_t serial = wl_display_next_serial(compositor->display);
    struct wl_resource *keyboard;
    wl_resource_for_each(keyboard, &seat->keyboards) {
        keyboard_send_keymap(seat, keyboard);
        if (seat->keyboard_focus && wl_resource_get_client(keyboard) == wl_resource_get_client(seat->keyboard_focus->resource))
            keyboard_send_modifiers(seat, keyboard, serial);
    }
}

static int names_unchanged(const seat_t *seat, const layout_names_t *names) {
    if (names->count != seat->layout_count) return 0;
    for (int index = 0; index < names->count; index++)
        if (strcmp(names->names[index], seat->layouts[index].name) != 0) return 0;
    return 1;
}

static void layouts_log(const seat_t *seat) {
    if (seat->layout_count > 1) fprintf(stderr, "[wayland] keyboard layout %s, second %s\n", seat->layouts[0].name, seat->layouts[1].name);
    else fprintf(stderr, "[wayland] keyboard layout %s\n", seat->layouts[0].name);
}

/* Reads keyboard.conf; the old layouts stay when a new one cannot be loaded. Returns 0 when a layout is active. */
static int layouts_reload(compositor_t *compositor) {
    seat_t *seat = &compositor->seat;
    layout_names_t names = config_read();
    if (names_unchanged(seat, &names)) return 0;
    keyboard_layout_t loaded[KEYBOARD_LAYOUT_LIMIT];
    int count = 0;
    for (int index = 0; index < names.count; index++)
        if (layout_load(seat, names.names[index], &loaded[count]) == 0) count++;
    if (count == 0) return seat->layout_count > 0 ? 0 : -1;
    for (int index = 0; index < seat->layout_count; index++) layout_release(&seat->layouts[index]);
    memcpy(seat->layouts, loaded, sizeof(loaded[0]) * (size_t)count);
    seat->layout_count = count;
    layout_activate(compositor, 0);
    layouts_log(seat);
    return 0;
}

static int config_changed(int descriptor, uint32_t mask, void *data) {
    (void)mask;
    char buffer[NOTIFY_BUFFER] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t length;
    int ours = 0;
    while ((length = read(descriptor, buffer, sizeof(buffer))) > 0)
        for (char *cursor = buffer; cursor < buffer + length; cursor += sizeof(struct inotify_event) + ((struct inotify_event *)cursor)->len) {
            const struct inotify_event *event = (const struct inotify_event *)cursor;
            if (event->len && strcmp(event->name, CONFIG_NAME) == 0) ours = 1;
        }
    if (ours) layouts_reload(data);
    return 0;
}

/* The setup wizard and Settings write keyboard.conf beside the old one and rename it over: IN_MOVED_TO, or IN_CLOSE_WRITE for an editor. */
static void config_watch(compositor_t *compositor) {
    int descriptor = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (descriptor < 0 || inotify_add_watch(descriptor, CONFIG_DIRECTORY, IN_CLOSE_WRITE | IN_MOVED_TO) < 0) {
        fprintf(stderr, "[wayland] cannot watch " CONFIG_DIRECTORY ": %s; layout changes need a restart\n", strerror(errno));
        if (descriptor >= 0) close(descriptor);
        return;
    }
    wl_event_loop_add_fd(compositor->loop, descriptor, WL_EVENT_READABLE, config_changed, compositor);
}

int keyboard_layout_initialize(compositor_t *compositor) {
    seat_t *seat = &compositor->seat;
    seat->xkb_context = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES | XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    if (!seat->xkb_context || layouts_reload(compositor) < 0) return -1;
    config_watch(compositor);
    return 0;
}

int keyboard_layout_key(compositor_t *compositor, uint32_t key, int pressed) {
    seat_t *seat = &compositor->seat;
    if (!pressed && key == seat->swallowed_key) { seat->swallowed_key = 0; return 1; }
    if (!pressed || key != KEY_SPACE || seat->layout_count < 2) return 0;
    if (xkb_state_mod_name_is_active(seat->xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) <= 0) return 0;
    seat->swallowed_key = key;
    layout_activate(compositor, (seat->active_layout + 1) % seat->layout_count);
    fprintf(stderr, "[wayland] keyboard layout switched to %s\n", seat->layouts[seat->active_layout].name);
    return 1;
}
