/* distribution/desktop/wayland_compositor/surface.c — wl_compositor, wl_surface and wl_region over wl_shm buffers. */
#include "compositor.h"
#include <stdlib.h>
#include <wayland-server-protocol.h>

#define COMPOSITOR_VERSION 5

static void resource_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

/* ── wl_region ─────────────────────────────────────────────────────────── */

static void region_add(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    pixman_region32_t *region = wl_resource_get_user_data(resource);
    if (width > 0 && height > 0) pixman_region32_union_rect(region, region, x, y, (uint32_t)width, (uint32_t)height);
}

static void region_subtract(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    pixman_region32_t *region = wl_resource_get_user_data(resource);
    if (width <= 0 || height <= 0) return;
    pixman_region32_t rectangle;
    pixman_region32_init_rect(&rectangle, x, y, (uint32_t)width, (uint32_t)height);
    pixman_region32_subtract(region, region, &rectangle);
    pixman_region32_fini(&rectangle);
}

static const struct wl_region_interface region_implementation = { resource_destroy, region_add, region_subtract };

static void region_resource_destroyed(struct wl_resource *resource) {
    pixman_region32_t *region = wl_resource_get_user_data(resource);
    pixman_region32_fini(region);
    free(region);
}

/* ── wl_surface ────────────────────────────────────────────────────────── */

surface_t *surface_from_resource(struct wl_resource *resource) {
    return wl_resource_get_user_data(resource);
}

static void surface_attach(struct wl_client *client, struct wl_resource *resource, struct wl_resource *buffer, int32_t x, int32_t y) {
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    surface->pending.buffer = buffer;
    surface->pending.buffer_attached = 1;
    surface->pending.offset_x = x;
    surface->pending.offset_y = y;
}

static void surface_damage(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    if (width > 0 && height > 0) pixman_region32_union_rect(&surface->pending.damage, &surface->pending.damage, x, y, (uint32_t)width, (uint32_t)height);
}

static void callback_resource_destroyed(struct wl_resource *resource) {
    wl_list_remove(wl_resource_get_link(resource));
}

static void surface_frame(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    surface_t *surface = surface_from_resource(resource);
    struct wl_resource *callback = wl_resource_create(client, &wl_callback_interface, 1, identifier);
    if (!callback) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(callback, NULL, NULL, callback_resource_destroyed);
    wl_list_insert(surface->pending.frame_callbacks.prev, wl_resource_get_link(callback));
}

static void surface_set_opaque_region(struct wl_client *client, struct wl_resource *resource, struct wl_resource *region) {
    (void)client; (void)resource; (void)region;   /* every surface is blended: an opaque hint saves nothing on the pixman path */
}

static void surface_set_input_region(struct wl_client *client, struct wl_resource *resource, struct wl_resource *region) {
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    surface->pending.input_changed = 1;
    surface->pending.input_everywhere = region == NULL;
    if (region) pixman_region32_copy(&surface->pending.input, wl_resource_get_user_data(region));
}

int surface_accepts_input(const surface_t *surface, position_t local) {
    if (local.x < 0 || local.y < 0 || local.x >= surface->width || local.y >= surface->height) return 0;
    return surface->input_everywhere || pixman_region32_contains_point(&surface->input, (int)local.x, (int)local.y, NULL);
}

static void buffer_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    surface_t *surface = wl_container_of(listener, surface, buffer_destroy_listener);
    wl_list_remove(&surface->buffer_destroy_listener.link);
    surface->buffer = NULL;
}

static void surface_buffer_replace(surface_t *surface, struct wl_resource *buffer) {
    if (surface->buffer == buffer) return;
    if (surface->buffer) {
        wl_list_remove(&surface->buffer_destroy_listener.link);
        wl_buffer_send_release(surface->buffer);
    }
    surface->buffer = buffer;
    surface->width = surface->height = 0;
    if (!buffer) return;
    struct wl_shm_buffer *shm_buffer = wl_shm_buffer_get(buffer);
    if (!shm_buffer) {
        wl_resource_post_error(surface->resource, WL_SURFACE_ERROR_INVALID_SIZE, "only wl_shm buffers are supported");
        surface->buffer = NULL;
        return;
    }
    surface->width = wl_shm_buffer_get_width(shm_buffer);
    surface->height = wl_shm_buffer_get_height(shm_buffer);
    surface->buffer_destroy_listener.notify = buffer_destroyed;
    wl_resource_add_destroy_listener(buffer, &surface->buffer_destroy_listener);
}

static void surface_commit(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    compositor_t *compositor = surface->compositor;
    if (surface->pending.buffer_attached) {
        if (surface->window && surface->buffer) window_damage(surface->window);   /* the old size */
        if (surface->layer && surface->layer->mapped) output_damage_box(compositor, &surface->layer->box);
        surface_buffer_replace(surface, surface->pending.buffer);
        surface->pending.buffer_attached = 0;
        pixman_region32_union_rect(&surface->pending.damage, &surface->pending.damage, 0, 0,
                                   (uint32_t)surface->width, (uint32_t)surface->height);
    }
    if (surface->pending.input_changed) {
        surface->input_everywhere = surface->pending.input_everywhere;
        pixman_region32_copy(&surface->input, &surface->pending.input);
        surface->pending.input_changed = 0;
    }
    wl_list_insert_list(&compositor->frame_callbacks, &surface->pending.frame_callbacks);
    wl_list_init(&surface->pending.frame_callbacks);
    if (surface->window) window_surface_committed(surface->window, &surface->pending.damage);
    else if (surface->layer) layer_surface_committed(surface->layer, &surface->pending.damage);
    else if (surface->is_cursor) seat_cursor_committed(compositor);
    pixman_region32_clear(&surface->pending.damage);
    surface->pending.offset_x = surface->pending.offset_y = 0;
    output_schedule_repaint(compositor);
}

static void surface_set_buffer_transform(struct wl_client *client, struct wl_resource *resource, int32_t transform) {
    (void)client;
    if (transform != WL_OUTPUT_TRANSFORM_NORMAL)
        wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_TRANSFORM, "only the normal transform is supported");
}

static void surface_set_buffer_scale(struct wl_client *client, struct wl_resource *resource, int32_t scale) {
    (void)client;
    if (scale != 1) wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE, "only scale 1 is supported");
}

static void surface_offset(struct wl_client *client, struct wl_resource *resource, int32_t x, int32_t y) {
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    surface->pending.offset_x = x;
    surface->pending.offset_y = y;
}

static const struct wl_surface_interface surface_implementation = {
    .destroy = resource_destroy, .attach = surface_attach, .damage = surface_damage, .frame = surface_frame,
    .set_opaque_region = surface_set_opaque_region, .set_input_region = surface_set_input_region, .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform, .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage, .offset = surface_offset,
};

static void surface_resource_destroyed(struct wl_resource *resource) {
    surface_t *surface = surface_from_resource(resource);
    if (surface->window) window_surface_destroyed(surface->window);
    if (surface->layer) layer_surface_destroyed(surface->layer);
    seat_surface_destroyed(surface->compositor, surface);
    if (surface->buffer) wl_list_remove(&surface->buffer_destroy_listener.link);
    struct wl_resource *callback, *next;
    wl_resource_for_each_safe(callback, next, &surface->pending.frame_callbacks) wl_resource_destroy(callback);
    pixman_region32_fini(&surface->pending.damage);
    pixman_region32_fini(&surface->pending.input);
    pixman_region32_fini(&surface->input);
    free(surface);
}

void surface_composite(surface_t *surface, pixman_image_t *destination, int32_t x, int32_t y) {
    struct wl_shm_buffer *buffer = surface->buffer ? wl_shm_buffer_get(surface->buffer) : NULL;
    if (!buffer) return;
    pixman_format_code_t format = wl_shm_buffer_get_format(buffer) == WL_SHM_FORMAT_ARGB8888 ? PIXMAN_a8r8g8b8 : PIXMAN_x8r8g8b8;
    wl_shm_buffer_begin_access(buffer);
    pixman_image_t *image = pixman_image_create_bits_no_clear(format, surface->width, surface->height,
                                                              wl_shm_buffer_get_data(buffer), wl_shm_buffer_get_stride(buffer));
    if (image) {
        pixman_image_composite32(PIXMAN_OP_OVER, image, NULL, destination, 0, 0, 0, 0, x, y, surface->width, surface->height);
        pixman_image_unref(image);
    }
    wl_shm_buffer_end_access(buffer);
}

/* ── wl_compositor ─────────────────────────────────────────────────────── */

static void compositor_create_surface(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    surface_t *surface = calloc(1, sizeof(*surface));
    if (!surface) { wl_client_post_no_memory(client); return; }
    surface->resource = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(resource), identifier);
    if (!surface->resource) { free(surface); wl_client_post_no_memory(client); return; }
    surface->compositor = wl_resource_get_user_data(resource);
    pixman_region32_init(&surface->pending.damage);
    pixman_region32_init(&surface->pending.input);
    pixman_region32_init(&surface->input);
    surface->input_everywhere = surface->pending.input_everywhere = 1;
    wl_list_init(&surface->pending.frame_callbacks);
    wl_resource_set_implementation(surface->resource, &surface_implementation, surface, surface_resource_destroyed);
}

static void compositor_create_region(struct wl_client *client, struct wl_resource *resource, uint32_t identifier) {
    (void)resource;
    pixman_region32_t *region = malloc(sizeof(*region));
    struct wl_resource *region_resource = region ? wl_resource_create(client, &wl_region_interface, 1, identifier) : NULL;
    if (!region_resource) { free(region); wl_client_post_no_memory(client); return; }
    pixman_region32_init(region);
    wl_resource_set_implementation(region_resource, &region_implementation, region, region_resource_destroyed);
}

static const struct wl_compositor_interface compositor_implementation = { compositor_create_surface, compositor_create_region };

static void compositor_bind(struct wl_client *client, void *data, uint32_t version, uint32_t identifier) {
    struct wl_resource *resource = wl_resource_create(client, &wl_compositor_interface, (int)version, identifier);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &compositor_implementation, data, NULL);
}

int surface_globals_initialize(compositor_t *compositor) {
    if (wl_display_init_shm(compositor->display) < 0) return -1;
    return wl_global_create(compositor->display, &wl_compositor_interface, COMPOSITOR_VERSION, compositor, compositor_bind) ? 0 : -1;
}
