/* distribution/desktop/wayland_compositor/xdg_shell/xdg_shell.c — xdg_wm_base: toplevel windows, configure, stacking, titles, move and resize requests. */
#include "compositor.h"
#include "xdg-shell-server-protocol.h"
#include <stdio.h>
#include <stdlib.h>

#define XDG_WM_BASE_VERSION 2
#define CASCADE_STEP        32
#define CASCADE_STEPS       8

static void resource_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

int window_visible(const window_t *window) {
    return window->mapped && !window->minimized;
}

void window_damage(window_t *window) {
    surface_t *surface = window->surface;
    box_t box = { window->x, window->y, surface->width, surface->height };
    if (window->mapped) output_damage_box(surface->compositor, &box);
}

void window_raise(window_t *window) {
    wl_list_remove(&window->link);
    wl_list_insert(&window->surface->compositor->windows, &window->link);
    window_damage(window);
}

static void state_add(struct wl_array *states, uint32_t value) {
    uint32_t *state = wl_array_add(states, sizeof(*state));
    if (state) *state = value;
}

static void placement_states(const window_t *window, struct wl_array *states) {
    if (window->placement == WINDOW_MAXIMIZED) state_add(states, XDG_TOPLEVEL_STATE_MAXIMIZED);
    if (window->placement == WINDOW_NORMAL || wl_resource_get_version(window->toplevel) < XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION) return;
    if (window->placement != WINDOW_SNAPPED_RIGHT) state_add(states, XDG_TOPLEVEL_STATE_TILED_LEFT);
    if (window->placement != WINDOW_SNAPPED_LEFT) state_add(states, XDG_TOPLEVEL_STATE_TILED_RIGHT);
    state_add(states, XDG_TOPLEVEL_STATE_TILED_TOP);
    state_add(states, XDG_TOPLEVEL_STATE_TILED_BOTTOM);
}

uint32_t window_send_configure(window_t *window, int activated) {
    if (!window->toplevel) return 0;
    const output_t *output = &window->surface->compositor->output;
    int activation_changed = window->activated != activated;
    window->activated = activated;
    struct wl_array states;
    wl_array_init(&states);
    if (activated) state_add(&states, XDG_TOPLEVEL_STATE_ACTIVATED);
    if (window->fullscreen) state_add(&states, XDG_TOPLEVEL_STATE_FULLSCREEN);
    if (window->resizing) state_add(&states, XDG_TOPLEVEL_STATE_RESIZING);
    placement_states(window, &states);
    int32_t width = window->fullscreen ? (int32_t)output->width : window->request_width;
    int32_t height = window->fullscreen ? (int32_t)output->height : window->request_height;
    xdg_toplevel_send_configure(window->toplevel, width, height, &states);
    wl_array_release(&states);
    uint32_t serial = wl_display_next_serial(window->surface->compositor->display);
    xdg_surface_send_configure(window->xdg_surface, serial);
    window->configured = 1;
    if (activation_changed) foreign_toplevel_window_changed(window);
    return serial;
}

/* The middle of the free room plus the cascade, wrapped so the window never reaches past the far edge. */
static int32_t cascaded_offset(int32_t free_room, int cascade) {
    return free_room > 0 ? (free_room / 2 + cascade) % (free_room + 1) : 0;
}

/* New windows open in the middle of the usable area, each a little lower and to the right of the last. */
static void window_place(window_t *window) {
    compositor_t *compositor = window->surface->compositor;
    static int cascade;
    if (window->fullscreen) { window->x = window->y = 0; return; }
    const box_t *usable = &compositor->output.usable;
    int32_t free_width = usable->width - window->surface->width, free_height = usable->height - window->surface->height;
    window->x = usable->x + cascaded_offset(free_width, cascade);
    window->y = usable->y + cascaded_offset(free_height, cascade);
    cascade = (cascade + CASCADE_STEP) % (CASCADE_STEP * CASCADE_STEPS);
}

static void window_map(window_t *window) {
    compositor_t *compositor = window->surface->compositor;
    window->mapped = 1;
    if (window->target_serial == 0) window_place(window);
    window_raise(window);
    seat_focus_window(compositor, window);
    foreign_toplevel_window_mapped(window);
    seat_pointer_refresh(compositor);
}

static void window_unmap(window_t *window) {
    window_damage(window);
    window->mapped = 0;
    seat_surface_hidden(window->surface->compositor, window->surface);
    window_switcher_window_gone(window->surface->compositor, window);
}

/* A resize from the left or top keeps the opposite edge still; a placement moves the window once its new size arrives. */
static void window_follow_size(window_t *window) {
    if (window->target_serial && (int32_t)(window->acked_serial - window->target_serial) >= 0) {
        window->x = window->target.x;
        window->y = window->target.y;
        window->target_serial = 0;
    }
    if (!window->resizing) return;
    if (window->resize_edges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) window->x = window->resize_start.x + window->resize_start.width - window->surface->width;
    if (window->resize_edges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) window->y = window->resize_start.y + window->resize_start.height - window->surface->height;
}

/* A commit on a toplevel: the first one asks for a configure, the first buffer maps the window. */
void window_surface_committed(window_t *window, pixman_region32_t *damage) {
    surface_t *surface = window->surface;
    if (!window->toplevel) return;
    if (!window->configured) { window_send_configure(window, 0); return; }
    if (!window->mapped && surface->buffer) {
        window_follow_size(window);
        window_map(window);
        return;
    }
    if (window->mapped && !surface->buffer) { window_unmap(window); return; }
    int32_t old_x = window->x, old_y = window->y;
    window->x += surface->pending.offset_x;
    window->y += surface->pending.offset_y;
    window_follow_size(window);
    if (window->x != old_x || window->y != old_y) {
        output_damage_box(surface->compositor, &(box_t){ old_x, old_y, surface->width, surface->height });
        window_damage(window);
    }
    pixman_region32_translate(damage, window->x, window->y);
    if (window_visible(window)) output_damage_region(surface->compositor, damage);
}

/* ── xdg_toplevel ──────────────────────────────────────────────────────── */

static void toplevel_set_parent(struct wl_client *client, struct wl_resource *resource, struct wl_resource *parent) {
    (void)client; (void)resource; (void)parent;   /* dialogs stack like any window until the shell groups them */
}

static void toplevel_set_title(struct wl_client *client, struct wl_resource *resource, const char *title) {
    (void)client;
    window_t *window = wl_resource_get_user_data(resource);
    if (!window) return;
    snprintf(window->title, sizeof(window->title), "%s", title);
    foreign_toplevel_window_changed(window);
}

static void toplevel_set_app_id(struct wl_client *client, struct wl_resource *resource, const char *app_id) {
    (void)client;
    window_t *window = wl_resource_get_user_data(resource);
    if (!window) return;
    snprintf(window->app_id, sizeof(window->app_id), "%s", app_id);
    foreign_toplevel_window_changed(window);
}

static void toplevel_show_window_menu(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                                      uint32_t serial, int32_t x, int32_t y) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)x; (void)y;   /* the title bar's own menu is drawn by the toolkit */
}

static void toplevel_move(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat, uint32_t serial) {
    (void)client; (void)seat; (void)serial;
    window_t *window = wl_resource_get_user_data(resource);
    if (window && window_visible(window) && !window->fullscreen) seat_begin_grab(window->surface->compositor, window, GRAB_MOVE);
}

static void toplevel_resize(struct wl_client *client, struct wl_resource *resource, struct wl_resource *seat,
                            uint32_t serial, uint32_t edges) {
    (void)client; (void)seat; (void)serial;
    window_t *window = wl_resource_get_user_data(resource);
    if (!window || !window_visible(window) || window->fullscreen || window->placement != WINDOW_NORMAL) return;
    window->resize_edges = edges;
    window->resize_start = (box_t){ window->x, window->y, window->surface->width, window->surface->height };
    seat_begin_grab(window->surface->compositor, window, GRAB_RESIZE);
}

static void toplevel_set_size(struct wl_client *client, struct wl_resource *resource, int32_t width, int32_t height) {
    (void)client; (void)resource; (void)width; (void)height;   /* resizing keeps a fixed minimum (window_state.c) */
}

static void toplevel_set_maximized(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = wl_resource_get_user_data(resource);
    if (window) window_set_placement(window, WINDOW_MAXIMIZED);
}

static void toplevel_unset_maximized(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = wl_resource_get_user_data(resource);
    if (window) window_set_placement(window, WINDOW_NORMAL);
}

static void toplevel_set_minimized(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_t *window = wl_resource_get_user_data(resource);
    if (window) window_set_minimized(window, 1);
}

/* The single output is the one asked for; the window moves to 0,0 and the configure carries the output size. */
static void window_set_fullscreen(window_t *window, int fullscreen) {
    if (!window) return;
    window_damage(window);
    window->fullscreen = fullscreen;
    if (window->mapped) window_place(window);
    window_damage(window);
    window_send_configure(window, window->activated);
    foreign_toplevel_window_changed(window);
}

static void toplevel_set_fullscreen(struct wl_client *client, struct wl_resource *resource, struct wl_resource *output) {
    (void)client; (void)output;
    window_set_fullscreen(wl_resource_get_user_data(resource), 1);
}

static void toplevel_unset_fullscreen(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    window_set_fullscreen(wl_resource_get_user_data(resource), 0);
}

static const struct xdg_toplevel_interface toplevel_implementation = {
    .destroy = resource_destroy, .set_parent = toplevel_set_parent, .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_app_id, .show_window_menu = toplevel_show_window_menu, .move = toplevel_move,
    .resize = toplevel_resize, .set_max_size = toplevel_set_size, .set_min_size = toplevel_set_size,
    .set_maximized = toplevel_set_maximized, .unset_maximized = toplevel_unset_maximized,
    .set_fullscreen = toplevel_set_fullscreen, .unset_fullscreen = toplevel_unset_fullscreen,
    .set_minimized = toplevel_set_minimized,
};

static void toplevel_resource_destroyed(struct wl_resource *resource) {
    window_t *window = wl_resource_get_user_data(resource);
    if (!window) return;
    if (window->mapped) window_unmap(window);
    foreign_toplevel_window_closed(window);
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
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;   /* toolkit windows have no shadow margin */
}

static void xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial) {
    (void)client;
    window_t *window = wl_resource_get_user_data(resource);
    if (window) window->acked_serial = serial;
}

static const struct xdg_surface_interface xdg_surface_implementation = {
    .destroy = resource_destroy, .get_toplevel = xdg_surface_get_toplevel, .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry, .ack_configure = xdg_surface_ack_configure,
};

/* Unmaps and frees the window; its xdg_surface and xdg_toplevel resources, if still alive, become inert. */
static void window_free(window_t *window) {
    wl_resource_set_user_data(window->xdg_surface, NULL);
    if (window->toplevel) {
        wl_resource_set_user_data(window->toplevel, NULL);
        foreign_toplevel_window_closed(window);
    }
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
    if (surface->window || surface->layer || surface->is_cursor) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "the surface already has a role");
        return;
    }
    window_t *window = calloc(1, sizeof(*window));
    if (window) window->xdg_surface = wl_resource_create(client, &xdg_surface_interface, wl_resource_get_version(resource), identifier);
    if (!window || !window->xdg_surface) { free(window); wl_client_post_no_memory(client); return; }
    window->surface = surface;
    wl_list_init(&window->handles);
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
