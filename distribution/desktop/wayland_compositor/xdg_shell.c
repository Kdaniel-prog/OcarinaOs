/* distribution/desktop/wayland_compositor/xdg_shell.c — xdg_wm_base: toplevel windows, configure, stacking, move. */
#include "compositor.h"
#include "xdg-shell-server-protocol.h"
#include <stdlib.h>

#define XDG_WM_BASE_VERSION 2
#define CASCADE_STEP        32

static void resource_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

void window_damage(window_t *window) {
    surface_t *surface = window->surface;
    if (window->mapped) output_damage_rectangle(surface->compositor, window->x, window->y, surface->width, surface->height);
}

void window_raise(window_t *window) {
    wl_list_remove(&window->link);
    wl_list_insert(&window->surface->compositor->windows, &window->link);
    window_damage(window);
}

/* The topmost mapped window containing (x, y), with the point in its surface coordinates. */
window_t *window_at(compositor_t *compositor, double x, double y, double *local_x, double *local_y) {
    window_t *window;
    wl_list_for_each(window, &compositor->windows, link) {
        if (!window->mapped) continue;
        double surface_x = x - window->x, surface_y = y - window->y;
        if (surface_x < 0 || surface_y < 0 || surface_x >= window->surface->width || surface_y >= window->surface->height) continue;
        *local_x = surface_x;
        *local_y = surface_y;
        return window;
    }
    return NULL;
}

void window_send_configure(window_t *window, int activated) {
    if (!window->toplevel) return;
    struct wl_array states;
    wl_array_init(&states);
    uint32_t *state = activated ? wl_array_add(&states, sizeof(*state)) : NULL;
    if (state) *state = XDG_TOPLEVEL_STATE_ACTIVATED;
    xdg_toplevel_send_configure(window->toplevel, 0, 0, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(window->xdg_surface, wl_display_next_serial(window->surface->compositor->display));
    window->configured = 1;
}

static void window_place(window_t *window) {
    compositor_t *compositor = window->surface->compositor;
    static int cascade;
    int32_t free_width = (int32_t)compositor->output.width - window->surface->width;
    int32_t free_height = (int32_t)compositor->output.height - window->surface->height;
    window->x = free_width > 0 ? free_width / 2 + cascade : 0;
    window->y = free_height > 0 ? free_height / 2 + cascade : 0;
    cascade = (cascade + CASCADE_STEP) % (CASCADE_STEP * 8);
}

/* A commit on a toplevel: the first one asks for a configure, the first buffer maps the window. */
void window_surface_committed(window_t *window, pixman_region32_t *damage) {
    surface_t *surface = window->surface;
    if (!window->toplevel) return;
    if (!window->configured) { window_send_configure(window, 0); return; }
    if (!window->mapped && surface->buffer) {
        window->mapped = 1;
        window_place(window);
        window_raise(window);
        seat_focus_window(surface->compositor, window);
        return;
    }
    if (window->mapped && !surface->buffer) {
        window_damage(window);
        window->mapped = 0;
        return;
    }
    if (surface->pending.offset_x || surface->pending.offset_y) {
        window_damage(window);
        window->x += surface->pending.offset_x;
        window->y += surface->pending.offset_y;
        window_damage(window);
    }
    pixman_region32_translate(damage, window->x, window->y);
    output_damage_region(surface->compositor, damage);
}

static void window_unmap(window_t *window) {
    window_damage(window);
    window->mapped = 0;
    seat_window_unmapped(window->surface->compositor, window);
}

/* ── xdg_toplevel ──────────────────────────────────────────────────────── */

static void toplevel_set_parent(struct wl_client *client, struct wl_resource *resource, struct wl_resource *parent) {
    (void)client; (void)resource; (void)parent;
}

static void toplevel_set_text(struct wl_client *client, struct wl_resource *resource, const char *text) {
    (void)client; (void)resource; (void)text;   /* title and app id: shown by the taskbar later */
}

static void toplevel_show_window_menu(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                                      uint32_t serial, int32_t x, int32_t y) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)x; (void)y;
}

static void toplevel_move(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat, uint32_t serial) {
    (void)client; (void)seat; (void)serial;
    window_t *window = wl_resource_get_user_data(resource);
    if (window && window->mapped) seat_begin_move(window->surface->compositor, window);
}

static void toplevel_resize(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                            uint32_t serial, uint32_t edges) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)edges;
}

static void toplevel_set_size(struct wl_client *client, struct wl_resource *resource, int32_t width, int32_t height) {
    (void)client; (void)resource; (void)width; (void)height;
}

static void toplevel_without_argument(struct wl_client *client, struct wl_resource *resource) {
    (void)client; (void)resource;   /* maximize, fullscreen and minimize arrive with the shell */
}

static void toplevel_set_fullscreen(struct wl_client *client, struct wl_resource *resource, struct wl_resource *output) {
    (void)client; (void)resource; (void)output;
}

static const struct xdg_toplevel_interface toplevel_implementation = {
    .destroy = resource_destroy, .set_parent = toplevel_set_parent, .set_title = toplevel_set_text,
    .set_app_id = toplevel_set_text, .show_window_menu = toplevel_show_window_menu, .move = toplevel_move,
    .resize = toplevel_resize, .set_max_size = toplevel_set_size, .set_min_size = toplevel_set_size,
    .set_maximized = toplevel_without_argument, .unset_maximized = toplevel_without_argument,
    .set_fullscreen = toplevel_set_fullscreen, .unset_fullscreen = toplevel_without_argument,
    .set_minimized = toplevel_without_argument,
};

static void toplevel_resource_destroyed(struct wl_resource *resource) {
    window_t *window = wl_resource_get_user_data(resource);
    if (!window) return;
    if (window->mapped) window_unmap(window);
    window->toplevel = NULL;
    window->configured = 0;
}

/* ── xdg_popup: refused for now, a popup is dismissed at once ──────────── */

static void popup_grab(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat, uint32_t serial) {
    (void)client; (void)resource; (void)seat; (void)serial;
}

static const struct xdg_popup_interface popup_implementation = { .destroy = resource_destroy, .grab = popup_grab };

/* ── xdg_surface ───────────────────────────────────────────────────────── */

static void xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    window_t *window = wl_resource_get_user_data(resource);
    if (window->toplevel) { wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "already a toplevel"); return; }
    window->toplevel = wl_resource_create(client, &xdg_toplevel_interface, wl_resource_get_version(resource), identifier);
    if (!window->toplevel) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(window->toplevel, &toplevel_implementation, window, toplevel_resource_destroyed);
}

static void xdg_surface_get_popup(struct wl_client *client, struct wl_resource *resource, uint32_t identifier,
                                  struct wl_resource *parent, struct wl_resource *positioner) {
    (void)parent; (void)positioner;
    struct wl_resource *popup = wl_resource_create(client, &xdg_popup_interface, wl_resource_get_version(resource), identifier);
    if (!popup) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(popup, &popup_implementation, NULL, NULL);
    xdg_popup_send_popup_done(popup);
}

static void xdg_surface_set_window_geometry(struct wl_client *client, struct wl_resource *resource,
                                            int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;   /* shadows: used once windows get borders */
}

static void xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial) {
    (void)client; (void)resource; (void)serial;
}

static const struct xdg_surface_interface xdg_surface_implementation = {
    .destroy = resource_destroy, .get_toplevel = xdg_surface_get_toplevel, .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry, .ack_configure = xdg_surface_ack_configure,
};

/* Unmaps and frees the window; its xdg_surface and xdg_toplevel resources, if still alive, become inert. */
static void window_free(window_t *window) {
    wl_resource_set_user_data(window->xdg_surface, NULL);
    if (window->toplevel) wl_resource_set_user_data(window->toplevel, NULL);
    if (window->mapped) window_unmap(window);
    window->surface->window = NULL;
    wl_list_remove(&window->link);
    free(window);
}

static void xdg_surface_resource_destroyed(struct wl_resource *resource) {
    window_t *window = wl_resource_get_user_data(resource);
    if (window) window_free(window);
}

void window_surface_destroyed(window_t *window) {
    window_free(window);
}

/* ── xdg_positioner: accepted and ignored until popups are placed ──────── */

static void positioner_ignore_size(struct wl_client *client, struct wl_resource *resource, int32_t width, int32_t height) {
    (void)client; (void)resource; (void)width; (void)height;
}

static void positioner_ignore_rectangle(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y,
                                        int32_t width, int32_t height) {
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void positioner_ignore_value(struct wl_client *client, struct wl_resource *resource, uint32_t value) {
    (void)client; (void)resource; (void)value;
}

static const struct xdg_positioner_interface positioner_implementation = {
    .destroy = resource_destroy, .set_size = positioner_ignore_size, .set_anchor_rect = positioner_ignore_rectangle,
    .set_anchor = positioner_ignore_value, .set_gravity = positioner_ignore_value,
    .set_constraint_adjustment = positioner_ignore_value, .set_offset = positioner_ignore_size,
};

/* ── xdg_wm_base ───────────────────────────────────────────────────────── */

static void wm_base_create_positioner(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    struct wl_resource *positioner = wl_resource_create(client, &xdg_positioner_interface, wl_resource_get_version(resource), identifier);
    if (!positioner) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(positioner, &positioner_implementation, NULL, NULL);
}

static void wm_base_get_xdg_surface(struct wl_client *client, struct wl_resource *resource, uint32_t identifier,
                                    struct wl_resource *surface_resource) {
    surface_t *surface = surface_from_resource(surface_resource);
    if (surface->window || surface->is_cursor) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "the surface already has a role");
        return;
    }
    window_t *window = calloc(1, sizeof(*window));
    if (window) window->xdg_surface = wl_resource_create(client, &xdg_surface_interface, wl_resource_get_version(resource), identifier);
    if (!window || !window->xdg_surface) { free(window); wl_client_post_no_memory(client); return; }
    window->surface = surface;
    surface->window = window;
    wl_list_insert(surface->compositor->windows.prev, &window->link);
    wl_resource_set_implementation(window->xdg_surface, &xdg_surface_implementation, window, xdg_surface_resource_destroyed);
}

static void wm_base_pong(struct wl_client *client, struct wl_resource *resource, uint32_t serial) {
    (void)client; (void)resource; (void)serial;
}

static const struct xdg_wm_base_interface wm_base_implementation = {
    .destroy = resource_destroy, .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface, .pong = wm_base_pong,
};

static void wm_base_bind(struct wl_client *client, void *data, uint32_t version, uint32_t identifier) {
    struct wl_resource *resource = wl_resource_create(client, &xdg_wm_base_interface, (int)version, identifier);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &wm_base_implementation, data, NULL);
}

int xdg_shell_initialize(compositor_t *compositor) {
    return wl_global_create(compositor->display, &xdg_wm_base_interface, XDG_WM_BASE_VERSION, compositor, wm_base_bind) ? 0 : -1;
}
