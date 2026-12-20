/* distribution/desktop/wayland_compositor/foreign_toplevel/foreign_toplevel.c — zwlr_foreign_toplevel_management_v1: the taskbar lists, activates, minimizes and closes windows (docs/desktop/compositor.md#taskbar-protocols). */
#include "compositor.h"
#include "wlr-foreign-toplevel-management-unstable-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#define FOREIGN_TOPLEVEL_VERSION 3

static void handle_state_send(window_t *window, struct wl_resource *handle) {
    struct wl_array states;
    wl_array_init(&states);
    uint32_t values[4];
    size_t count = 0;
    if (window->placement == WINDOW_MAXIMIZED) values[count++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED;
    if (window->minimized) values[count++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED;
    if (window->activated && !window->minimized) values[count++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED;
    if (window->fullscreen && wl_resource_get_version(handle) >= ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN_SINCE_VERSION)
        values[count++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN;
    for (size_t index = 0; index < count; index++) {
        uint32_t *state = wl_array_add(&states, sizeof(*state));
        if (state) *state = values[index];
    }
    zwlr_foreign_toplevel_handle_v1_send_state(handle, &states);
    wl_array_release(&states);
}

static void handle_details_send(window_t *window, struct wl_resource *handle) {
    zwlr_foreign_toplevel_handle_v1_send_title(handle, window->title);
    zwlr_foreign_toplevel_handle_v1_send_app_id(handle, window->app_id);
    handle_state_send(window, handle);
    zwlr_foreign_toplevel_handle_v1_send_done(handle);
}

/* ── zwlr_foreign_toplevel_handle_v1 ───────────────────────────────────── */

static window_t *handle_window(struct wl_resource *handle) {
    return wl_resource_get_user_data(handle);
}

static void handle_set_maximized(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = handle_window(resource);
    if (window) window_set_placement(window, WINDOW_MAXIMIZED);
}

static void handle_unset_maximized(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = handle_window(resource);
    if (window) window_set_placement(window, WINDOW_NORMAL);
}

static void handle_set_minimized(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = handle_window(resource);
    if (window) window_set_minimized(window, 1);
}

static void handle_unset_minimized(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = handle_window(resource);
    if (window) window_activate(window);
}

static void handle_activate(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat) {
    (void)client; (void)seat;
    window_t *window = handle_window(resource);
    if (window) window_activate(window);
}

static void handle_close(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = handle_window(resource);
    if (window && window->toplevel) xdg_toplevel_send_close(window->toplevel);
}

static void handle_set_rectangle(struct wl_client *client, struct wl_resource *resource, struct wl_resource *surface,
                                 int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client; (void)resource; (void)surface; (void)x; (void)y; (void)width; (void)height;   /* minimizing does not animate */
}

static void handle_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void handle_set_fullscreen(struct wl_client *client, struct wl_resource *resource, struct wl_resource *output) {
    (void)client; (void)resource; (void)output;   /* only the application itself goes fullscreen */
}

static void handle_unset_fullscreen(struct wl_client *client, struct wl_resource *resource) {
    (void)client; (void)resource;
}

static const struct zwlr_foreign_toplevel_handle_v1_interface handle_implementation = {
    .set_maximized = handle_set_maximized, .unset_maximized = handle_unset_maximized, .set_minimized = handle_set_minimized,
    .unset_minimized = handle_unset_minimized, .activate = handle_activate, .close = handle_close,
    .set_rectangle = handle_set_rectangle, .destroy = handle_destroy, .set_fullscreen = handle_set_fullscreen,
    .unset_fullscreen = handle_unset_fullscreen,
};

static void handle_resource_destroyed(struct wl_resource *resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static void handle_create(window_t *window, struct wl_resource *manager) {
    struct wl_client *client = wl_resource_get_client(manager);
    struct wl_resource *handle = wl_resource_create(client, &zwlr_foreign_toplevel_handle_v1_interface, wl_resource_get_version(manager), 0);
    if (!handle) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(handle, &handle_implementation, window, handle_resource_destroyed);
    wl_list_insert(window->handles.prev, wl_resource_get_link(handle));
    zwlr_foreign_toplevel_manager_v1_send_toplevel(manager, handle);
    handle_details_send(window, handle);
}

void foreign_toplevel_window_mapped(window_t *window) {
    if (!wl_list_empty(&window->handles)) return;
    struct wl_resource *manager;
    wl_resource_for_each(manager, &window->surface->compositor->toplevel_managers) handle_create(window, manager);
}

void foreign_toplevel_window_changed(window_t *window) {
    struct wl_resource *handle;
    wl_resource_for_each(handle, &window->handles) handle_details_send(window, handle);
}

void foreign_toplevel_window_closed(window_t *window) {
    struct wl_resource *handle, *next;
    wl_resource_for_each_safe(handle, next, &window->handles) {
        zwlr_foreign_toplevel_handle_v1_send_closed(handle);
        wl_resource_set_user_data(handle, NULL);
        wl_list_remove(wl_resource_get_link(handle));
        wl_list_init(wl_resource_get_link(handle));
    }
}

/* ── zwlr_foreign_toplevel_manager_v1 ──────────────────────────────────── */

static void manager_stop(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    zwlr_foreign_toplevel_manager_v1_send_finished(resource);
    wl_list_remove(wl_resource_get_link(resource));
    wl_list_init(wl_resource_get_link(resource));
}

static const struct zwlr_foreign_toplevel_manager_v1_interface manager_implementation = { .stop = manager_stop };

static void manager_resource_destroyed(struct wl_resource *resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static void manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t identifier) {
    compositor_t *compositor = data;
    struct wl_resource *manager = wl_resource_create(client, &zwlr_foreign_toplevel_manager_v1_interface, (int)version, identifier);
    if (!manager) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(manager, &manager_implementation, compositor, manager_resource_destroyed);
    wl_list_insert(&compositor->toplevel_managers, wl_resource_get_link(manager));
    window_t *window;
    wl_list_for_each_reverse(window, &compositor->windows, link)
        if (window->mapped && window->toplevel) handle_create(window, manager);
}

int foreign_toplevel_initialize(compositor_t *compositor) {
    wl_list_init(&compositor->toplevel_managers);
    return wl_global_create(compositor->display, &zwlr_foreign_toplevel_manager_v1_interface, FOREIGN_TOPLEVEL_VERSION, compositor, manager_bind) ? 0 : -1;
}
