/* distribution/desktop/wayland_compositor/window_switcher/window_switcher.c — Alt+Tab: thumbnails of the open windows while Alt is held (docs/desktop/compositor.md#alt-tab). */
#include "compositor.h"
#include <linux/input-event-codes.h>

#define THUMBNAIL_WIDTH     240
#define THUMBNAIL_HEIGHT    150
#define CELL_PADDING        10
#define CELL_GAP            12
#define PANEL_PADDING       16
#define PANEL_SCREEN_SHARE  0.9
#define SELECTED_BORDER     3
#define PANEL_COLOR         { 0x2C00, 0x2C00, 0x2C00, 0xF000 }   /* surface_acrylic of docs/design/mockups.css, nearly opaque */
#define SELECTED_FILL       { 0xFFFF, 0xFFFF, 0xFFFF, 0x1400 }
#define SELECTED_STROKE     { 0x4C00, 0xC200, 0xFFFF, 0xFFFF }   /* the accent */

static int32_t cell_width(const window_switcher_t *switcher, const output_t *output) {
    int32_t fitting = (int32_t)(output->width * PANEL_SCREEN_SHARE - 2 * PANEL_PADDING + CELL_GAP) / switcher->count - CELL_GAP;
    int32_t wanted = THUMBNAIL_WIDTH + 2 * CELL_PADDING;
    return fitting < wanted ? fitting : wanted;
}

static box_t cell_box(const window_switcher_t *switcher, const output_t *output, int index) {
    int32_t width = cell_width(switcher, output);
    return (box_t){ switcher->panel.x + PANEL_PADDING + index * (width + CELL_GAP), switcher->panel.y + PANEL_PADDING,
                    width, switcher->panel.height - 2 * PANEL_PADDING };
}

static void switcher_layout(compositor_t *compositor) {
    window_switcher_t *switcher = &compositor->switcher;
    const output_t *output = &compositor->output;
    int32_t width = switcher->count * (cell_width(switcher, output) + CELL_GAP) - CELL_GAP + 2 * PANEL_PADDING;
    int32_t height = THUMBNAIL_HEIGHT + 2 * CELL_PADDING + 2 * PANEL_PADDING;
    switcher->panel = (box_t){ ((int32_t)output->width - width) / 2, ((int32_t)output->height - height) / 2, width, height };
}

/* Every window on the screen or minimized, topmost (the one used last) first. */
static void switcher_open(compositor_t *compositor) {
    window_switcher_t *switcher = &compositor->switcher;
    switcher->count = 0;
    window_t *window;
    wl_list_for_each(window, &compositor->windows, link)
        if (window->mapped && switcher->count < WINDOW_SWITCHER_LIMIT) switcher->windows[switcher->count++] = window;
    if (switcher->count == 0) return;
    switcher->open = 1;
    switcher->selected = switcher->count > 1 ? 1 : 0;
    switcher_layout(compositor);
    output_damage_box(compositor, &switcher->panel);
}

static void switcher_close(compositor_t *compositor, int activate) {
    window_switcher_t *switcher = &compositor->switcher;
    switcher->open = 0;
    output_damage_box(compositor, &switcher->panel);
    if (activate && switcher->selected < switcher->count) window_activate(switcher->windows[switcher->selected]);
}

static int alt_held(compositor_t *compositor) {
    return xkb_state_mod_name_is_active(compositor->seat.xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
}

static int shift_held(compositor_t *compositor) {
    return xkb_state_mod_name_is_active(compositor->seat.xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
}

int window_switcher_key(compositor_t *compositor, uint32_t key, int pressed) {
    window_switcher_t *switcher = &compositor->switcher;
    if (!switcher->open) {
        if (!pressed || key != KEY_TAB || !alt_held(compositor)) return 0;
        switcher_open(compositor);
        return 1;
    }
    if (key == KEY_TAB) {
        if (pressed) switcher->selected = (switcher->selected + (shift_held(compositor) ? switcher->count - 1 : 1)) % switcher->count;
        output_damage_box(compositor, &switcher->panel);
        return 1;
    }
    if (key == KEY_ESC) { if (pressed) switcher_close(compositor, 0); return 1; }
    if (!pressed && (key == KEY_LEFTALT || key == KEY_RIGHTALT)) { switcher_close(compositor, 1); return 1; }
    return 1;
}

/* The window's buffer scaled into the box, keeping its proportions. */
static void thumbnail_draw(surface_t *surface, pixman_image_t *screen, const box_t *box) {
    struct wl_shm_buffer *buffer = surface->buffer ? wl_shm_buffer_get(surface->buffer) : NULL;
    if (!buffer || surface->width <= 0 || surface->height <= 0) return;
    double scale_x = (double)box->width / surface->width, scale_y = (double)box->height / surface->height;
    double scale = scale_x < scale_y ? scale_x : scale_y;
    int32_t width = (int32_t)(surface->width * scale), height = (int32_t)(surface->height * scale);
    int32_t x = box->x + (box->width - width) / 2, y = box->y + (box->height - height) / 2;
    pixman_format_code_t format = wl_shm_buffer_get_format(buffer) == WL_SHM_FORMAT_ARGB8888 ? PIXMAN_a8r8g8b8 : PIXMAN_x8r8g8b8;
    wl_shm_buffer_begin_access(buffer);
    pixman_image_t *image = pixman_image_create_bits_no_clear(format, surface->width, surface->height,
                                                              wl_shm_buffer_get_data(buffer), wl_shm_buffer_get_stride(buffer));
    if (image) {
        pixman_transform_t transform;
        pixman_transform_init_scale(&transform, pixman_double_to_fixed(1 / scale), pixman_double_to_fixed(1 / scale));
        pixman_image_set_transform(image, &transform);
        pixman_image_set_filter(image, PIXMAN_FILTER_GOOD, NULL, 0);
        pixman_image_composite32(PIXMAN_OP_OVER, image, NULL, screen, 0, 0, 0, 0, x, y, width, height);
        pixman_image_unref(image);
    }
    wl_shm_buffer_end_access(buffer);
}

static void selection_draw(pixman_image_t *screen, const box_t *cell) {
    pixman_color_t fill = SELECTED_FILL, stroke = SELECTED_STROKE;
    pixman_box32_t inside = { cell->x, cell->y, cell->x + cell->width, cell->y + cell->height };
    pixman_box32_t edges[] = {
        { inside.x1, inside.y1, inside.x2, inside.y1 + SELECTED_BORDER }, { inside.x1, inside.y2 - SELECTED_BORDER, inside.x2, inside.y2 },
        { inside.x1, inside.y1, inside.x1 + SELECTED_BORDER, inside.y2 }, { inside.x2 - SELECTED_BORDER, inside.y1, inside.x2, inside.y2 },
    };
    pixman_image_fill_boxes(PIXMAN_OP_OVER, screen, &fill, 1, &inside);
    pixman_image_fill_boxes(PIXMAN_OP_OVER, screen, &stroke, sizeof(edges) / sizeof(edges[0]), edges);
}

void window_switcher_draw(compositor_t *compositor, pixman_image_t *screen) {
    window_switcher_t *switcher = &compositor->switcher;
    if (!switcher->open) return;
    pixman_color_t panel_color = PANEL_COLOR;
    const box_t *panel = &switcher->panel;
    pixman_box32_t panel_box = { panel->x, panel->y, panel->x + panel->width, panel->y + panel->height };
    pixman_image_fill_boxes(PIXMAN_OP_OVER, screen, &panel_color, 1, &panel_box);
    for (int index = 0; index < switcher->count; index++) {
        box_t cell = cell_box(switcher, &compositor->output, index);
        if (index == switcher->selected) selection_draw(screen, &cell);
        box_t inside = { cell.x + CELL_PADDING, cell.y + CELL_PADDING, cell.width - 2 * CELL_PADDING, cell.height - 2 * CELL_PADDING };
        thumbnail_draw(switcher->windows[index]->surface, screen, &inside);
    }
}

void window_switcher_window_gone(compositor_t *compositor, window_t *window) {
    window_switcher_t *switcher = &compositor->switcher;
    for (int index = 0; index < switcher->count; index++) {
        if (switcher->windows[index] != window) continue;
        for (int later = index; later + 1 < switcher->count; later++) switcher->windows[later] = switcher->windows[later + 1];
        switcher->count--;
        if (switcher->selected >= switcher->count) switcher->selected = switcher->count - 1;
        break;
    }
    if (!switcher->open) return;
    output_damage_box(compositor, &switcher->panel);
    if (switcher->count <= 0) { switcher->open = 0; return; }
    switcher_layout(compositor);
    output_damage_box(compositor, &switcher->panel);
}
