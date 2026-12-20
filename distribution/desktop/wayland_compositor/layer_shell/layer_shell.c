/* distribution/desktop/wayland_compositor/layer_shell/layer_shell.c — zwlr_layer_shell_v1: the wallpaper, the taskbar and the Start menu as layer surfaces (docs/desktop/compositor.md#layer-shell). */
#include "compositor.h"
#include "wlr-layer-shell-unstable-v1-server-protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LAYER_SHELL_VERSION 4
#define ANCHOR_HORIZONTAL   (ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)
#define ANCHOR_VERTICAL     (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)

static void resource_destroy(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static int layer_damage_box(const layer_surface_t *layer, box_t *box) {
    *box = (box_t){ layer->box.x, layer->box.y, layer->surface->width, layer->surface->height };
    return layer->mapped;
}

static void layer_damage(layer_surface_t *layer) {
    box_t box;
    if (layer_damage_box(layer, &box)) output_damage_box(layer->surface->compositor, &box);
}

/* One axis: the length (stretched when 0) and the start, from the anchors on both ends and the margins. */
static void axis_place(int32_t bounds_start, int32_t bounds_length, const int32_t margins[2], const int anchored[2], uint32_t wanted,
                       int32_t *start, int32_t *length) {
    *length = wanted ? (int32_t)wanted : bounds_length - margins[0] - margins[1];
    if (anchored[0] && !anchored[1]) *start = bounds_start + margins[0];
    else if (anchored[1] && !anchored[0]) *start = bounds_start + bounds_length - margins[1] - *length;
    else *start = bounds_start + margins[0] + (bounds_length - margins[0] - margins[1] - *length) / 2;
}

static void layer_place(layer_surface_t *layer, const box_t *bounds) {
    const layer_state_t *state = &layer->current;
    int horizontal[2] = { !!(state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT), !!(state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) };
    int vertical[2] = { !!(state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP), !!(state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) };
    int32_t margins_x[2] = { state->margin_left, state->margin_right }, margins_y[2] = { state->margin_top, state->margin_bottom };
    axis_place(bounds->x, bounds->width, margins_x, horizontal, state->width, &layer->box.x, &layer->box.width);
    axis_place(bounds->y, bounds->height, margins_y, vertical, state->height, &layer->box.y, &layer->box.height);
}

/* An exclusive zone counts on the one edge the surface hugs: anchored there alone, or there and along both neighbours. */
static void usable_shrink(const layer_surface_t *layer, box_t *usable) {
    const layer_state_t *state = &layer->current;
    uint32_t anchor = state->anchor;
    int32_t zone = state->exclusive_zone;
    if (anchor == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP || anchor == (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ANCHOR_HORIZONTAL)) {
        usable->y += zone + state->margin_top;
        usable->height -= zone + state->margin_top;
    } else if (anchor == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM || anchor == (ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ANCHOR_HORIZONTAL)) {
        usable->height -= zone + state->margin_bottom;
    } else if (anchor == ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT || anchor == (ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ANCHOR_VERTICAL)) {
        usable->x += zone + state->margin_left;
        usable->width -= zone + state->margin_left;
    } else if (anchor == ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT || anchor == (ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT | ANCHOR_VERTICAL)) {
        usable->width -= zone + state->margin_right;
    }
}

static int layer_arranged(const layer_surface_t *layer) {
    return layer->resource && layer->initialized;
}

/* A configure only when the size changed: the others need not redraw. */
static void layer_configure(layer_surface_t *layer) {
    if (layer->box.width == layer->sent_width && layer->box.height == layer->sent_height) return;
    layer->sent_width = layer->box.width;
    layer->sent_height = layer->box.height;
    zwlr_layer_surface_v1_send_configure(layer->resource, wl_display_next_serial(layer->surface->compositor->display),
                                         (uint32_t)layer->box.width, (uint32_t)layer->box.height);
}

/* Exclusive surfaces first, top layer down, each shrinking the usable area; then the rest inside it (zone -1: the whole screen). */
static void layers_arrange(compositor_t *compositor) {
    output_t *output = &compositor->output;
    box_t whole = { 0, 0, (int32_t)output->width, (int32_t)output->height }, usable = whole;
    layer_surface_t *layer;
    for (int index = LAYER_COUNT - 1; index >= 0; index--)
        wl_list_for_each(layer, &compositor->layers[index], link)
            if (layer_arranged(layer) && layer->current.exclusive_zone > 0) { layer_place(layer, &usable); usable_shrink(layer, &usable); }
    for (int index = LAYER_COUNT - 1; index >= 0; index--)
        wl_list_for_each(layer, &compositor->layers[index], link) {
            if (!layer_arranged(layer)) continue;
            if (layer->current.exclusive_zone <= 0) layer_place(layer, layer->current.exclusive_zone < 0 ? &whole : &usable);
            layer_configure(layer);
        }
    output_damage_whole(compositor);
    if (memcmp(&usable, &output->usable, sizeof(usable)) == 0) return;
    output->usable = usable;
    windows_usable_area_changed(compositor);
}

void layer_shell_output_resized(compositor_t *compositor) {
    layers_arrange(compositor);
}

layer_surface_t *layer_surface_named(compositor_t *compositor, const char *name_space) {
    layer_surface_t *layer;
    for (int index = 0; index < LAYER_COUNT; index++)
        wl_list_for_each(layer, &compositor->layers[index], link)
            if (layer->mapped && strcmp(layer->name_space, name_space) == 0) return layer;
    return NULL;
}

layer_surface_t *layer_surface_exclusive(compositor_t *compositor) {
    static const uint32_t layers[] = { ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP };
    for (size_t index = 0; index < sizeof(layers) / sizeof(layers[0]); index++) {
        layer_surface_t *layer;
        wl_list_for_each_reverse(layer, &compositor->layers[layers[index]], link)
            if (layer->mapped && layer->current.keyboard_interactivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) return layer;
    }
    return NULL;
}

static void layer_unmap(layer_surface_t *layer) {
    compositor_t *compositor = layer->surface->compositor;
    layer_damage(layer);
    layer->mapped = 0;
    seat_surface_hidden(compositor, layer->surface);
    seat_keyboard_exclusive_changed(compositor);
}

/* Width 0 needs both side anchors, height 0 both top and bottom ones. */
static int layer_state_valid(layer_surface_t *layer) {
    const layer_state_t *state = &layer->current;
    if ((state->width == 0 && (state->anchor & ANCHOR_HORIZONTAL) != ANCHOR_HORIZONTAL) ||
        (state->height == 0 && (state->anchor & ANCHOR_VERTICAL) != ANCHOR_VERTICAL)) {
        wl_resource_post_error(layer->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE, "a size of 0 needs anchors on both sides");
        return 0;
    }
    return 1;
}

void layer_surface_committed(layer_surface_t *layer, pixman_region32_t *damage) {
    compositor_t *compositor = layer->surface->compositor;
    if (!layer->resource) return;
    int changed = memcmp(&layer->pending, &layer->current, sizeof(layer->pending)) != 0;
    int keyboard_changed = layer->pending.keyboard_interactivity != layer->current.keyboard_interactivity;
    if (layer->pending.layer != layer->current.layer) {
        wl_list_remove(&layer->link);
        wl_list_insert(compositor->layers[layer->pending.layer].prev, &layer->link);
    }
    layer->current = layer->pending;
    if (!layer_state_valid(layer)) return;
    if (layer->mapped && !layer->surface->buffer) { layer_unmap(layer); layer->initialized = 0; layers_arrange(compositor); return; }
    if (!layer->initialized) {
        layer->initialized = 1;
        layer->sent_width = layer->sent_height = -1;
        layers_arrange(compositor);
        return;
    }
    if (changed) layers_arrange(compositor);
    if (!layer->mapped && layer->surface->buffer) {
        layer->mapped = 1;
        layer_damage(layer);
        seat_keyboard_exclusive_changed(compositor);
        seat_pointer_refresh(compositor);
        fprintf(stderr, "[wayland] layer surface %s mapped at %d,%d %dx%d\n", layer->name_space, layer->box.x, layer->box.y,
                layer->surface->width, layer->surface->height);
        return;
    }
    if (keyboard_changed) seat_keyboard_exclusive_changed(compositor);
    pixman_region32_translate(damage, layer->box.x, layer->box.y);
    output_damage_region(compositor, damage);
}

/* ── zwlr_layer_surface_v1 ─────────────────────────────────────────────── */

static layer_surface_t *layer_from(struct wl_resource *resource) {
    return wl_resource_get_user_data(resource);
}

static void layer_set_size(struct wl_client *client, struct wl_resource *resource, uint32_t width, uint32_t height) {
    (void)client;
    layer_surface_t *layer = layer_from(resource);
    if (layer) { layer->pending.width = width; layer->pending.height = height; }
}

static void layer_set_anchor(struct wl_client *client, struct wl_resource *resource, uint32_t anchor) {
    (void)client;
    layer_surface_t *layer = layer_from(resource);
    if (anchor > (ANCHOR_HORIZONTAL | ANCHOR_VERTICAL)) { wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR, "unknown anchor"); return; }
    if (layer) layer->pending.anchor = anchor;
}

static void layer_set_exclusive_zone(struct wl_client *client, struct wl_resource *resource, int32_t zone) {
    (void)client;
    layer_surface_t *layer = layer_from(resource);
    if (layer) layer->pending.exclusive_zone = zone;
}

static void layer_set_margin(struct wl_client *client, struct wl_resource *resource, int32_t top, int32_t right, int32_t bottom, int32_t left) {
    (void)client;
    layer_surface_t *layer = layer_from(resource);
    if (!layer) return;
    layer->pending.margin_top = top;
    layer->pending.margin_right = right;
    layer->pending.margin_bottom = bottom;
    layer->pending.margin_left = left;
}

static void layer_set_keyboard_interactivity(struct wl_client *client, struct wl_resource *resource, uint32_t interactivity) {
    (void)client;
    layer_surface_t *layer = layer_from(resource);
    if (interactivity > ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY, "unknown keyboard interactivity");
        return;
    }
    if (layer) layer->pending.keyboard_interactivity = interactivity;
}

static void layer_get_popup(struct wl_client *client, struct wl_resource *resource, struct wl_resource *popup) {
    (void)client; (void)resource; (void)popup;   /* xdg popups are dismissed at once (xdg_shell.c) */
}

static void layer_ack_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial) {
    (void)client; (void)resource; (void)serial;
}

static void layer_set_layer(struct wl_client *client, struct wl_resource *resource, uint32_t layer_index) {
    (void)client;
    layer_surface_t *layer = layer_from(resource);
    if (layer_index >= LAYER_COUNT) { wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "unknown layer"); return; }
    if (layer) layer->pending.layer = layer_index;
}

static void layer_set_exclusive_edge(struct wl_client *client, struct wl_resource *resource, uint32_t edge) {
    (void)client; (void)resource; (void)edge;   /* version 5 only; version 4 is offered */
}

static const struct zwlr_layer_surface_v1_interface layer_surface_implementation = {
    .set_size = layer_set_size, .set_anchor = layer_set_anchor, .set_exclusive_zone = layer_set_exclusive_zone,
    .set_margin = layer_set_margin, .set_keyboard_interactivity = layer_set_keyboard_interactivity, .get_popup = layer_get_popup,
    .ack_configure = layer_ack_configure, .destroy = resource_destroy, .set_layer = layer_set_layer,
    .set_exclusive_edge = layer_set_exclusive_edge,
};

static void layer_free(layer_surface_t *layer) {
    compositor_t *compositor = layer->surface->compositor;
    int was_mapped = layer->mapped;
    if (was_mapped) layer_unmap(layer);
    if (layer->resource) wl_resource_set_user_data(layer->resource, NULL);
    layer->surface->layer = NULL;
    wl_list_remove(&layer->link);
    free(layer);
    layers_arrange(compositor);
}

static void layer_resource_destroyed(struct wl_resource *resource) {
    layer_surface_t *layer = layer_from(resource);
    if (!layer) return;
    layer->resource = NULL;
    layer_free(layer);
}

void layer_surface_destroyed(layer_surface_t *layer) {
    layer_free(layer);
}

/* ── zwlr_layer_shell_v1 ───────────────────────────────────────────────── */

static void shell_get_layer_surface(struct wl_client *client, struct wl_resource *resource, uint32_t identifier,
                                    struct wl_resource *surface_resource, struct wl_resource *output, uint32_t layer_index, const char *name_space) {
    (void)output;   /* one output */
    compositor_t *compositor = wl_resource_get_user_data(resource);
    surface_t *surface = surface_from_resource(surface_resource);
    if (surface->window || surface->layer || surface->is_cursor) { wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_ROLE, "the surface already has a role"); return; }
    if (layer_index >= LAYER_COUNT) { wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "unknown layer"); return; }
    layer_surface_t *layer = calloc(1, sizeof(*layer));
    if (layer) layer->resource = wl_resource_create(client, &zwlr_layer_surface_v1_interface, wl_resource_get_version(resource), identifier);
    if (!layer || !layer->resource) { free(layer); wl_client_post_no_memory(client); return; }
    layer->surface = surface;
    layer->pending.layer = layer->current.layer = layer_index;
    snprintf(layer->name_space, sizeof(layer->name_space), "%s", name_space);
    surface->layer = layer;
    wl_list_insert(compositor->layers[layer_index].prev, &layer->link);
    wl_resource_set_implementation(layer->resource, &layer_surface_implementation, layer, layer_resource_destroyed);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_implementation = {
    .get_layer_surface = shell_get_layer_surface, .destroy = resource_destroy,
};

static void layer_shell_bind(struct wl_client *client, void *data, uint32_t version, uint32_t identifier) {
    struct wl_resource *resource = wl_resource_create(client, &zwlr_layer_shell_v1_interface, (int)version, identifier);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &layer_shell_implementation, data, NULL);
}

int layer_shell_initialize(compositor_t *compositor) {
    for (int index = 0; index < LAYER_COUNT; index++) wl_list_init(&compositor->layers[index]);
    return wl_global_create(compositor->display, &zwlr_layer_shell_v1_interface, LAYER_SHELL_VERSION, compositor, layer_shell_bind) ? 0 : -1;
}
