/* distribution/desktop/shell/taskbar/running/running.c — the window list client of zwlr_foreign_toplevel_management_v1. */
#include "running.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MANAGER_VERSION 3u
#define SEAT_VERSION    1u

static void handle_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, const char *title) {
    running_window_t *window = data;
    (void)handle;
    snprintf(window->title, sizeof(window->title), "%s", title);
}

static void handle_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, const char *app_id) {
    running_window_t *window = data;
    (void)handle;
    snprintf(window->app_id, sizeof(window->app_id), "%s", app_id);
}

static void handle_output(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, struct wl_output *output) {
    (void)data; (void)handle; (void)output;   /* one screen */
}

static void handle_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, struct wl_array *states) {
    running_window_t *window = data;
    (void)handle;
    int was_activated = window->activated;
    window->activated = window->minimized = 0;
    uint32_t *state;
    wl_array_for_each(state, states) {
        if (*state == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) window->activated = 1;
        else if (*state == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) window->minimized = 1;
    }
    if (window->activated && !was_activated) window->activated_order = ++window->list->activations;
}

static void handle_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
    running_window_t *window = data;
    (void)handle;
    toolkit_window_redraw(window->list->window);
}

static void handle_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle) {
    running_window_t *window = data;
    running_list_t *list = window->list;
    for (int index = 0; index < list->count; index++) {
        if (list->windows[index] != window) continue;
        memmove(&list->windows[index], &list->windows[index + 1], sizeof(list->windows[0]) * (size_t)(list->count - index - 1));
        list->count--;
        break;
    }
    zwlr_foreign_toplevel_handle_v1_destroy(handle);
    free(window);
    toolkit_window_redraw(list->window);
}

static void handle_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *handle, struct zwlr_foreign_toplevel_handle_v1 *parent) {
    (void)data; (void)handle; (void)parent;   /* dialogs get their own button for now */
}

static const struct zwlr_foreign_toplevel_handle_v1_listener handle_listener = {
    .title = handle_title, .app_id = handle_app_id, .output_enter = handle_output, .output_leave = handle_output,
    .state = handle_state, .done = handle_done, .closed = handle_closed, .parent = handle_parent,
};

static void manager_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *manager, struct zwlr_foreign_toplevel_handle_v1 *handle) {
    running_list_t *list = data;
    (void)manager;
    running_window_t *window = list->count < RUNNING_LIMIT ? calloc(1, sizeof(*window)) : NULL;
    if (!window) { zwlr_foreign_toplevel_handle_v1_destroy(handle); return; }
    window->handle = handle;
    window->list = list;
    list->windows[list->count++] = window;
    zwlr_foreign_toplevel_handle_v1_add_listener(handle, &handle_listener, window);
}

static void manager_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *manager) {
    running_list_t *list = data;
    zwlr_foreign_toplevel_manager_v1_destroy(manager);
    list->manager = NULL;
}

static const struct zwlr_foreign_toplevel_manager_v1_listener manager_listener = { .toplevel = manager_toplevel, .finished = manager_finished };

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    running_list_t *list = data;
    if (strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0 && !list->manager) {
        list->manager = wl_registry_bind(registry, name, &zwlr_foreign_toplevel_manager_v1_interface, version < MANAGER_VERSION ? version : MANAGER_VERSION);
        zwlr_foreign_toplevel_manager_v1_add_listener(list->manager, &manager_listener, list);
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !list->seat) {
        list->seat = wl_registry_bind(registry, name, &wl_seat_interface, SEAT_VERSION);
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = { registry_global, registry_global_remove };

int running_initialize(running_list_t *list, toolkit_window_t *window) {
    *list = (running_list_t){ .window = window };
    struct wl_display *display = toolkit_window_display(window);
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, list);
    wl_display_roundtrip(display);
    wl_registry_destroy(registry);
    return list->manager ? 0 : -1;
}

running_window_t *running_latest(running_list_t *list, const char *app_id) {
    running_window_t *latest = NULL;
    for (int index = 0; index < list->count; index++) {
        running_window_t *window = list->windows[index];
        if (strcmp(window->app_id, app_id) == 0 && (!latest || window->activated_order >= latest->activated_order)) latest = window;
    }
    return latest;
}

int running_count(const running_list_t *list, const char *app_id) {
    int count = 0;
    for (int index = 0; index < list->count; index++) count += strcmp(list->windows[index]->app_id, app_id) == 0;
    return count;
}

void running_activate(running_window_t *window) {
    zwlr_foreign_toplevel_handle_v1_activate(window->handle, window->list->seat);
}

void running_minimize(running_window_t *window) {
    zwlr_foreign_toplevel_handle_v1_set_minimized(window->handle);
}

void running_close(running_window_t *window) {
    zwlr_foreign_toplevel_handle_v1_close(window->handle);
}
