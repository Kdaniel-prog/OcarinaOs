/* distribution/desktop/wayland_compositor/xdg_shell/window_state.c — maximize, minimize, snapping to half the screen and interactive resize (docs/desktop/compositor.md#window-management). */
#include "compositor.h"
#include "xdg-shell-server-protocol.h"

#define WINDOW_MINIMUM_WIDTH  360
#define WINDOW_MINIMUM_HEIGHT 240

box_t window_placement_box(compositor_t *compositor, window_placement_t placement) {
    box_t usable = compositor->output.usable;
    int32_t half = usable.width / 2;
    if (placement == WINDOW_SNAPPED_LEFT) return (box_t){ usable.x, usable.y, half, usable.height };
    if (placement == WINDOW_SNAPPED_RIGHT) return (box_t){ usable.x + half, usable.y, usable.width - half, usable.height };
    return usable;
}

/* The window gets its new size in a configure and moves to box once it has drawn that size. */
static void window_configure_box(window_t *window, box_t box) {
    window->request_width = box.width;
    window->request_height = box.height;
    window->target = box;
    window->target_serial = window_send_configure(window, window->activated);
}

void window_set_placement(window_t *window, window_placement_t placement) {
    if (window->fullscreen) return;
    if (window->placement == WINDOW_NORMAL && placement != WINDOW_NORMAL && window->mapped)
        window->restore = (box_t){ window->x, window->y, window->surface->width, window->surface->height };
    window->placement = placement;
    if (placement != WINDOW_NORMAL) window_configure_box(window, window_placement_box(window->surface->compositor, placement));
    else if (window->restore.width > 0) window_configure_box(window, window->restore);
    else window_send_configure(window, window->activated);
    foreign_toplevel_window_changed(window);
}

void window_set_minimized(window_t *window, int minimized) {
    if (window->minimized == minimized || !window->mapped) return;
    compositor_t *compositor = window->surface->compositor;
    window_damage(window);
    window->minimized = minimized;
    window_damage(window);
    if (minimized) seat_surface_hidden(compositor, window->surface);
    seat_pointer_refresh(compositor);
    foreign_toplevel_window_changed(window);
}

void window_activate(window_t *window) {
    if (!window->mapped) return;
    compositor_t *compositor = window->surface->compositor;
    window_set_minimized(window, 0);
    seat_focus_window(compositor, window);
    seat_pointer_refresh(compositor);
}

static int32_t at_least(int32_t value, int32_t minimum) {
    return value < minimum ? minimum : value;
}

void window_resize_motion(window_t *window, position_t pointer, position_t start) {
    int32_t delta_x = (int32_t)(pointer.x - start.x), delta_y = (int32_t)(pointer.y - start.y);
    uint32_t edges = window->resize_edges;
    int32_t width = window->resize_start.width, height = window->resize_start.height;
    if (edges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) width += delta_x;
    if (edges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) width -= delta_x;
    if (edges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) height += delta_y;
    if (edges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) height -= delta_y;
    width = at_least(width, WINDOW_MINIMUM_WIDTH);
    height = at_least(height, WINDOW_MINIMUM_HEIGHT);
    if (width == window->request_width && height == window->request_height) return;
    window->request_width = width;
    window->request_height = height;
    window_send_configure(window, window->activated);
}

void windows_usable_area_changed(compositor_t *compositor) {
    window_t *window;
    wl_list_for_each(window, &compositor->windows, link)
        if (window->placement != WINDOW_NORMAL) window_set_placement(window, window->placement);
}

void windows_output_resized(compositor_t *compositor) {
    window_t *window;
    wl_list_for_each(window, &compositor->windows, link)
        if (window->fullscreen) window_send_configure(window, window->activated);
}
