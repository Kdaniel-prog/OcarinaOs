/* distribution/desktop/toolkit/chrome.c — the window frame: title bar with minimize, maximize and close, and the resize borders (docs/desktop/compositor.md#window-chrome). */
#include "toolkit_private.h"
#include "xdg-shell-client-protocol.h"

#define TITLE_BAR_HEIGHT     44.0f     /* 44 px hit targets (docs/desktop/ui-design.md#accessibility) */
#define CAPTION_WIDTH        46.0f
#define CAPTION_ICON_SIZE    16.0f
#define TITLE_ICON_SIZE      16.0f
#define TITLE_PADDING        14.0f
#define TITLE_GAP            10.0f
#define TITLE_TEXT_SIZE      13.0f
#define CLOSE_HOVER          0xFFC42B1Cu   /* .window .close:hover */
#define CLOSE_PRESSED        0xE6C42B1Cu
#define BORDER_WIDTH         6.0f
#define CORNER_LENGTH        16.0f

typedef enum { CAPTION_MINIMIZE, CAPTION_MAXIMIZE, CAPTION_CLOSE, CAPTION_COUNT } caption_t;

static const char *caption_icon(const toolkit_window_t *window, caption_t caption) {
    if (caption == CAPTION_MINIMIZE) return "ic_fluent_subtract_16_regular";
    if (caption == CAPTION_CLOSE) return "ic_fluent_dismiss_16_regular";
    return window->maximized ? "ic_fluent_square_multiple_16_regular" : "ic_fluent_maximize_16_regular";
}

static const char *caption_name(const toolkit_window_t *window, caption_t caption) {
    if (caption == CAPTION_MINIMIZE) return "Minimize";
    if (caption == CAPTION_CLOSE) return "Close";
    return window->maximized ? "Restore" : "Maximize";
}

static void caption_button(toolkit_canvas_t *canvas, caption_t caption, const toolkit_rectangle_t *area) {
    toolkit_window_t *window = canvas->window;
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ *area, 0, NULL, 0 }, &(toolkit_next_t){ caption_name(window, caption), 0, TOOLKIT_ROLE_BUTTON }, NULL);
    toolkit_color_t fill = 0, color = window->active ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_TERTIARY;
    if (caption == CAPTION_CLOSE && (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED))) {
        fill = (state & TOOLKIT_PRESSED) ? CLOSE_PRESSED : CLOSE_HOVER;
        color = TOOLKIT_COLOR_TEXT_PRIMARY;
    } else if (state & TOOLKIT_PRESSED) fill = TOOLKIT_COLOR_CONTROL_PRESSED;
    else if (state & TOOLKIT_HOVERED) fill = TOOLKIT_COLOR_CONTROL_HOVER;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, 0, fill, NULL, 0, 0 });
    float icon_x = area->x + (area->width - CAPTION_ICON_SIZE) / 2, icon_y = area->y + (area->height - CAPTION_ICON_SIZE) / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ caption_icon(window, caption), { icon_x, icon_y, CAPTION_ICON_SIZE, CAPTION_ICON_SIZE }, color });
    if (!(state & TOOLKIT_ACTIVATED)) return;
    if (caption == CAPTION_MINIMIZE) toolkit_window_minimize(window);
    else if (caption == CAPTION_MAXIMIZE) toolkit_window_toggle_maximize(window);
    else toolkit_window_close(window);
}

float toolkit_title_bar(toolkit_canvas_t *canvas, const toolkit_title_bar_t *bar) {
    toolkit_window_t *window = canvas->window;
    float width = canvas->width, buttons = CAPTION_COUNT * CAPTION_WIDTH;
    toolkit_rectangle_t drag = { 0, 0, width - buttons, TITLE_BAR_HEIGHT };
    uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ drag, 0, NULL, 0 }, &(toolkit_next_t){ 0 }, NULL);
    if (state & TOOLKIT_PRESSED) toolkit_window_move(window);
    if ((state & TOOLKIT_ACTIVATED) && (state & TOOLKIT_DOUBLE)) toolkit_window_toggle_maximize(window);
    float x = TITLE_PADDING;
    if (bar->icon) {
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ bar->icon, { x, (TITLE_BAR_HEIGHT - TITLE_ICON_SIZE) / 2, TITLE_ICON_SIZE, TITLE_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
        x += TITLE_ICON_SIZE + TITLE_GAP;
    }
    toolkit_text_t title = { bar->title ? bar->title : window->title, x, 0, TITLE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                             window->active ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_TERTIARY, 0 };
    title.y = (TITLE_BAR_HEIGHT - toolkit_text_line_height(canvas, TITLE_TEXT_SIZE)) / 2;
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &(toolkit_rectangle_t){ x, 0, drag.width - x, TITLE_BAR_HEIGHT });
    toolkit_draw_text(canvas, &title);
    toolkit_clip_restore(canvas, &saved);
    for (int caption = 0; caption < CAPTION_COUNT; caption++)
        caption_button(canvas, (caption_t)caption, &(toolkit_rectangle_t){ drag.width + caption * CAPTION_WIDTH, 0, CAPTION_WIDTH, TITLE_BAR_HEIGHT });
    return TITLE_BAR_HEIGHT;
}

/* Thin regions along the window's edges and corners: a press there resizes from that side. */
void toolkit_window_edges(toolkit_canvas_t *canvas) {
    float width = canvas->width, height = canvas->height;
    const struct { toolkit_rectangle_t area; uint32_t edges; } borders[] = {
        { { CORNER_LENGTH, 0, width - 2 * CORNER_LENGTH, BORDER_WIDTH }, XDG_TOPLEVEL_RESIZE_EDGE_TOP },
        { { CORNER_LENGTH, height - BORDER_WIDTH, width - 2 * CORNER_LENGTH, BORDER_WIDTH }, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM },
        { { 0, CORNER_LENGTH, BORDER_WIDTH, height - 2 * CORNER_LENGTH }, XDG_TOPLEVEL_RESIZE_EDGE_LEFT },
        { { width - BORDER_WIDTH, CORNER_LENGTH, BORDER_WIDTH, height - 2 * CORNER_LENGTH }, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT },
        { { 0, 0, CORNER_LENGTH, BORDER_WIDTH }, XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT },
        { { 0, 0, BORDER_WIDTH, CORNER_LENGTH }, XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT },
        { { width - CORNER_LENGTH, 0, CORNER_LENGTH, BORDER_WIDTH }, XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT },
        { { width - BORDER_WIDTH, 0, BORDER_WIDTH, CORNER_LENGTH }, XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT },
        { { 0, height - BORDER_WIDTH, CORNER_LENGTH, BORDER_WIDTH }, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT },
        { { 0, height - CORNER_LENGTH, BORDER_WIDTH, CORNER_LENGTH }, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT },
        { { width - CORNER_LENGTH, height - BORDER_WIDTH, CORNER_LENGTH, BORDER_WIDTH }, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT },
        { { width - BORDER_WIDTH, height - CORNER_LENGTH, BORDER_WIDTH, CORNER_LENGTH }, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT },
    };
    for (size_t index = 0; index < sizeof(borders) / sizeof(borders[0]); index++) {
        uint32_t state = toolkit_region_with(canvas, &(toolkit_region_t){ borders[index].area, 0, NULL, 0 }, &(toolkit_next_t){ 0 }, NULL);
        if (state & TOOLKIT_PRESSED) toolkit_window_resize(canvas->window, borders[index].edges);
    }
}
