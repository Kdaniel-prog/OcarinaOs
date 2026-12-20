/* distribution/desktop/wayland_compositor/scene.c — stacking order: background and bottom layers, windows, top and overlay layers (docs/desktop/compositor.md#stacking). */
#include "compositor.h"
#include "wlr-layer-shell-unstable-v1-server-protocol.h"

#define SNAP_PREVIEW_FILL   { 0x4C00, 0xC200, 0xFFFF, 0x3000 }   /* the accent at 19% */
#define SNAP_PREVIEW_STROKE { 0x4C00, 0xC200, 0xFFFF, 0xA000 }
#define SNAP_PREVIEW_INSET  8
#define SNAP_PREVIEW_BORDER 2

window_t *scene_top_window(compositor_t *compositor) {
    window_t *window;
    wl_list_for_each(window, &compositor->windows, link)
        if (window_visible(window)) return window;
    return NULL;
}

/* A fullscreen window on top covers the taskbar too, like a game on Windows, until Start or a taskbar menu opens over it. */
static int top_layer_covered(compositor_t *compositor) {
    window_t *top = scene_top_window(compositor);
    return top && top->fullscreen && !layer_surface_exclusive(compositor);
}

static layer_surface_t *layer_at(compositor_t *compositor, uint32_t layer, position_t screen, position_t *local) {
    layer_surface_t *candidate;
    wl_list_for_each_reverse(candidate, &compositor->layers[layer], link) {
        if (!candidate->mapped) continue;
        position_t inside = { screen.x - candidate->box.x, screen.y - candidate->box.y };
        if (!surface_accepts_input(candidate->surface, inside)) continue;
        *local = inside;
        return candidate;
    }
    return NULL;
}

static window_t *window_at(compositor_t *compositor, position_t screen, position_t *local) {
    window_t *window;
    wl_list_for_each(window, &compositor->windows, link) {
        if (!window_visible(window)) continue;
        position_t inside = { screen.x - window->x, screen.y - window->y };
        if (!surface_accepts_input(window->surface, inside)) continue;
        *local = inside;
        return window;
    }
    return NULL;
}

surface_t *scene_surface_at(compositor_t *compositor, position_t screen, position_t *local) {
    layer_surface_t *layer = layer_at(compositor, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, screen, local);
    if (!layer && !top_layer_covered(compositor)) layer = layer_at(compositor, ZWLR_LAYER_SHELL_V1_LAYER_TOP, screen, local);
    if (layer) return layer->surface;
    window_t *window = window_at(compositor, screen, local);
    if (window) return window->surface;
    layer = layer_at(compositor, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, screen, local);
    if (!layer) layer = layer_at(compositor, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, screen, local);
    return layer ? layer->surface : NULL;
}

static void layer_compose(compositor_t *compositor, uint32_t layer, pixman_image_t *screen) {
    layer_surface_t *surface;
    wl_list_for_each(surface, &compositor->layers[layer], link)
        if (surface->mapped) surface_composite(surface->surface, screen, surface->box.x, surface->box.y);
}

/* Where the window being dragged would land: a tinted box with an accent border. */
static void snap_preview_draw(compositor_t *compositor, pixman_image_t *screen) {
    window_placement_t placement = compositor->seat.snap_preview;
    if (placement == WINDOW_NORMAL) return;
    box_t box = window_placement_box(compositor, placement);
    pixman_color_t fill_color = SNAP_PREVIEW_FILL, stroke_color = SNAP_PREVIEW_STROKE;
    pixman_box32_t inner = { box.x + SNAP_PREVIEW_INSET, box.y + SNAP_PREVIEW_INSET,
                             box.x + box.width - SNAP_PREVIEW_INSET, box.y + box.height - SNAP_PREVIEW_INSET };
    pixman_box32_t edges[] = {
        { inner.x1, inner.y1, inner.x2, inner.y1 + SNAP_PREVIEW_BORDER }, { inner.x1, inner.y2 - SNAP_PREVIEW_BORDER, inner.x2, inner.y2 },
        { inner.x1, inner.y1, inner.x1 + SNAP_PREVIEW_BORDER, inner.y2 }, { inner.x2 - SNAP_PREVIEW_BORDER, inner.y1, inner.x2, inner.y2 },
    };
    pixman_image_fill_boxes(PIXMAN_OP_OVER, screen, &fill_color, 1, &inner);
    pixman_image_fill_boxes(PIXMAN_OP_OVER, screen, &stroke_color, sizeof(edges) / sizeof(edges[0]), edges);
}

void scene_compose(compositor_t *compositor, pixman_image_t *screen) {
    int covered = top_layer_covered(compositor);
    layer_compose(compositor, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, screen);
    layer_compose(compositor, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, screen);
    if (covered) layer_compose(compositor, ZWLR_LAYER_SHELL_V1_LAYER_TOP, screen);
    window_t *window;
    wl_list_for_each_reverse(window, &compositor->windows, link)
        if (window_visible(window)) surface_composite(window->surface, screen, window->x, window->y);
    snap_preview_draw(compositor, screen);
    if (!covered) layer_compose(compositor, ZWLR_LAYER_SHELL_V1_LAYER_TOP, screen);
    layer_compose(compositor, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, screen);
    window_switcher_draw(compositor, screen);
}
