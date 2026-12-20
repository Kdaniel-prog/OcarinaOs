/* distribution/desktop/toolkit/menu.c — the context menu of docs/design/desktop-context-menu-mockup.png, drawn inside the window. */
#include "toolkit_private.h"
#include <xkbcommon/xkbcommon-keysyms.h>

#define MENU_WIDTH          300.0f
#define MENU_PADDING        4.0f
#define MENU_RADIUS         8.0f
#define MENU_FILL           0xFF2C2C2Cu
#define MENU_MARGIN         8.0f
#define ITEM_HEIGHT         44.0f
#define ITEM_RADIUS         4.0f
#define ITEM_PADDING        14.0f
#define ITEM_ICON_SIZE      20.0f
#define ITEM_TEXT_SIZE      14.0f
#define SHORTCUT_TEXT_SIZE  12.8f
#define SEPARATOR_HEIGHT    9.0f
#define HOVER_FILL          0x0FFFFFFFu
#define MENU_GROUP          (TOOLKIT_GROUP_LIMIT - 1)

void toolkit_menu_open(toolkit_menu_state_t *state, float x, float y) {
    *state = (toolkit_menu_state_t){ 1, 1, x, y };
}

int toolkit_menu_key(toolkit_menu_state_t *state, const toolkit_key_t *key) {
    if (!state->open || key->keysym != XKB_KEY_Escape) return 0;
    state->open = 0;
    return 1;
}

static float menu_height(const toolkit_menu_t *menu) {
    float height = 2 * MENU_PADDING;
    for (int index = 0; index < menu->count; index++) height += ITEM_HEIGHT + (index && menu->items[index].separator_before ? SEPARATOR_HEIGHT : 0);
    return height;
}

/* Inside the window: to the left of the point near the right edge, above it near the bottom. */
static toolkit_rectangle_t menu_area(const toolkit_canvas_t *canvas, const toolkit_menu_t *menu) {
    toolkit_rectangle_t area = { menu->state->x, menu->state->y, MENU_WIDTH, menu_height(menu) };
    if (area.x + area.width > canvas->width - MENU_MARGIN) area.x = canvas->width - MENU_MARGIN - area.width;
    if (area.y + area.height > canvas->height - MENU_MARGIN) area.y = area.y - area.height;
    if (area.y + area.height > canvas->height - MENU_MARGIN) area.y = canvas->height - MENU_MARGIN - area.height;
    if (area.x < MENU_MARGIN) area.x = MENU_MARGIN;
    if (area.y < MENU_MARGIN) area.y = MENU_MARGIN;
    return area;
}

static int item_draw(toolkit_canvas_t *canvas, const toolkit_menu_item_t *item, const toolkit_rectangle_t *row) {
    toolkit_next(canvas, &(toolkit_next_t){ .name = item->label });
    uint32_t flags = TOOLKIT_REGION_FOCUSABLE | TOOLKIT_REGION_MENU_ITEM | (item->disabled ? TOOLKIT_REGION_DISABLED : 0);
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *row, flags, NULL, MENU_GROUP });
    if (state & (TOOLKIT_HOVERED | TOOLKIT_FOCUSED | TOOLKIT_PRESSED))
        toolkit_draw_box(canvas, &(toolkit_box_t){ *row, ITEM_RADIUS, HOVER_FILL, NULL, 0, 0 });
    toolkit_color_t color = item->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_PRIMARY;
    float x = row->x + ITEM_PADDING;
    if (item->icon)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ item->icon, { x, row->y + (row->height - ITEM_ICON_SIZE) / 2, ITEM_ICON_SIZE, ITEM_ICON_SIZE }, color });
    x += ITEM_ICON_SIZE + ITEM_PADDING;
    float right = row->x + row->width - ITEM_PADDING;
    if (item->shortcut) {
        toolkit_text_t shortcut = { item->shortcut, 0, 0, SHORTCUT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_TERTIARY, 0 };
        right -= toolkit_text_width(canvas, &shortcut);
        shortcut.x = right;
        shortcut.y = row->y + (row->height - toolkit_text_line_height(canvas, SHORTCUT_TEXT_SIZE)) / 2;
        toolkit_draw_text(canvas, &shortcut);
        right -= ITEM_PADDING;
    }
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ item->label, x, row->y + (row->height - toolkit_text_line_height(canvas, ITEM_TEXT_SIZE)) / 2,
                                                         ITEM_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, color, right - x });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, row, ITEM_RADIUS);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

int toolkit_menu(toolkit_canvas_t *canvas, const toolkit_menu_t *menu) {
    toolkit_menu_state_t *state = menu->state;
    if (!state->open) return -1;
    toolkit_modal_begin(canvas);
    if (toolkit_region(canvas, &(toolkit_region_t){ { 0, 0, canvas->width, canvas->height }, 0, NULL, 0 }) & (TOOLKIT_ACTIVATED | TOOLKIT_SECONDARY)) {
        state->open = 0;
        return -1;
    }
    toolkit_rectangle_t area = menu_area(canvas, menu);
    toolkit_region(canvas, &(toolkit_region_t){ area, 0, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ area, MENU_RADIUS, MENU_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    if (state->fresh) { toolkit_focus_next(canvas); state->fresh = 0; }
    float y = area.y + MENU_PADDING;
    int chosen = -1;
    for (int index = 0; index < menu->count; index++) {
        if (index && menu->items[index].separator_before) {
            toolkit_draw_box(canvas, &(toolkit_box_t){ { area.x + MENU_PADDING, y + SEPARATOR_HEIGHT / 2, area.width - 2 * MENU_PADDING, 1 }, 0,
                                                       TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
            y += SEPARATOR_HEIGHT;
        }
        toolkit_rectangle_t row = { area.x + MENU_PADDING, y, area.width - 2 * MENU_PADDING, ITEM_HEIGHT };
        if (item_draw(canvas, &menu->items[index], &row)) chosen = index;
        y += ITEM_HEIGHT;
    }
    if (chosen >= 0) state->open = 0;
    return chosen;
}
