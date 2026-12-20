/* distribution/desktop/file_explorer/toolbar/toolbar.c — the address row (Back, Forward, Up, Refresh, breadcrumbs, search) and the command bar. */
#include "file_explorer/file_explorer.h"
#include <stdio.h>
#include <string.h>

#define EDGE                8.0f
#define NAVIGATION_BUTTON   36.0f
#define BUTTON_GAP          4.0f
#define ICON_SIZE           20.0f
#define FIELD_HEIGHT        34.0f
#define SEARCH_WIDTH        280.0f
#define CRUMB_TEXT_SIZE     14.0f
#define CRUMB_PADDING       8.0f
#define CHEVRON_SIZE        16.0f
#define CRUMB_LIMIT         32
#define COMMAND_HEIGHT      34.0f
#define COMMAND_TEXT_SIZE   14.0f
#define COMMAND_PADDING     12.0f
#define SEPARATOR_GAP       8.0f
#define FIELD_FILL          0x0FFFFFFFu

typedef struct {
    const char *icon;                      /* NULL: none */
    const char *label;                     /* NULL: icon only */
    const char *name;                      /* read aloud; the label when NULL */
    int         disabled;
    int         trailing_chevron;          /* opens a menu */
} tool_button_t;

static float tool_button_width(toolkit_canvas_t *canvas, const tool_button_t *button) {
    if (!button->label) return NAVIGATION_BUTTON;
    toolkit_text_t text = { button->label, 0, 0, COMMAND_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, 0, 0 };
    return 2 * COMMAND_PADDING + toolkit_text_width(canvas, &text) + (button->icon ? ICON_SIZE + COMMAND_PADDING / 2 : 0) +
           (button->trailing_chevron ? CHEVRON_SIZE + COMMAND_PADDING / 2 : 0);
}

/* A flat toolbar button; returns 1 when activated. */
static int tool_button(toolkit_canvas_t *canvas, const tool_button_t *button, const toolkit_rectangle_t *area) {
    toolkit_next(canvas, &(toolkit_next_t){ button->name ? button->name : button->label, 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE | (button->disabled ? TOOLKIT_REGION_DISABLED : 0), NULL, 0 });
    if (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED)) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, ROW_HOVER_FILL, NULL, 0, 0 });
    toolkit_color_t color = button->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_PRIMARY;
    float centre = area->y + area->height / 2, x = button->label ? area->x + COMMAND_PADDING : area->x + (area->width - ICON_SIZE) / 2;
    if (button->icon) {
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ button->icon, { x, centre - ICON_SIZE / 2, ICON_SIZE, ICON_SIZE }, color });
        x += ICON_SIZE + COMMAND_PADDING / 2;
    }
    if (button->label) {
        toolkit_text_t text = { button->label, x, centre - toolkit_text_line_height(canvas, COMMAND_TEXT_SIZE) / 2, COMMAND_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, color, 0 };
        toolkit_draw_text(canvas, &text);
        x += toolkit_text_width(canvas, &text) + COMMAND_PADDING / 2;
    }
    if (button->trailing_chevron)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_chevron_down_16_regular", { x, centre - CHEVRON_SIZE / 2, CHEVRON_SIZE, CHEVRON_SIZE }, color });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, CONTROL_RADIUS);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

/* ── Breadcrumbs ───────────────────────────────────────────────────────── */

typedef struct {
    char  label[LISTING_NAME_CAPACITY];
    char  path[LISTING_PATH_CAPACITY];
    float width;
} crumb_t;

/* "Home > Documents > Work" for the home folder, "OcarinaOs (C:) > usr > share" elsewhere. */
static int crumbs_build(const explorer_t *explorer, crumb_t *crumbs) {
    const char *path = explorer->listing.path, *home = explorer->user.home;
    int count = 0;
    if (path[0] != '/') {
        listing_location_name(path, home, crumbs[0].label, sizeof(crumbs[0].label));
        snprintf(crumbs[0].path, sizeof(crumbs[0].path), "%s", path);
        return 1;
    }
    size_t home_length = strlen(home), start = 0;
    int inside_home = strcmp(home, "/") != 0 && strncmp(path, home, home_length) == 0 && (path[home_length] == '/' || path[home_length] == 0);
    if (inside_home) { snprintf(crumbs[0].label, sizeof(crumbs[0].label), "Home"); start = home_length; }
    else snprintf(crumbs[0].label, sizeof(crumbs[0].label), "OcarinaOs (C:)");
    snprintf(crumbs[0].path, sizeof(crumbs[0].path), "%.*s", start ? (int)start : 1, start ? path : "/");
    count = 1;
    for (size_t index = start; path[index] && count < CRUMB_LIMIT;) {
        while (path[index] == '/') index++;
        size_t end = index;
        while (path[end] && path[end] != '/') end++;
        if (end == index) break;
        snprintf(crumbs[count].label, sizeof(crumbs[count].label), "%.*s", (int)(end - index), path + index);
        snprintf(crumbs[count].path, sizeof(crumbs[count].path), "%.*s", (int)end, path);
        count++;
        index = end;
    }
    return count;
}

/* The current folder, the last crumb, is semibold: measuring and drawing use the same weight, so it never gets cut. */
static toolkit_weight_t crumb_weight(int index, int count) {
    return index == count - 1 ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR;
}

static void address_field_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const toolkit_rectangle_t *area) {
    if (explorer->editing_address) {
        toolkit_focus_next(canvas);
        toolkit_next(canvas, &(toolkit_next_t){ .name = "Address: type a folder and press Enter" });
        toolkit_text_field(canvas, &(toolkit_text_field_t){ *area, explorer->address, sizeof(explorer->address), "Type a folder, for example /home", NULL, CRUMB_TEXT_SIZE });
        return;
    }
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Address: click to type a folder" });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, FIELD_FILL, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, CONTROL_RADIUS);
    if (state & TOOLKIT_ACTIVATED) {
        explorer->editing_address = 1;
        snprintf(explorer->address, sizeof(explorer->address), "%s", explorer->listing.path[0] == '/' ? explorer->listing.path : "");
        return;
    }
    static crumb_t crumbs[CRUMB_LIMIT];
    int count = crumbs_build(explorer, crumbs), first = count;
    float centre = area->y + area->height / 2, room = area->width - 3 * CRUMB_PADDING - ICON_SIZE, used = 0;
    for (; first > 0; first--) {
        toolkit_text_t text = { crumbs[first - 1].label, 0, 0, CRUMB_TEXT_SIZE, crumb_weight(first - 1, count), 0, 0 };
        crumbs[first - 1].width = toolkit_text_width(canvas, &text) + 2 * CRUMB_PADDING;
        if (used + crumbs[first - 1].width + CHEVRON_SIZE > room && first < count) break;
        used += crumbs[first - 1].width + CHEVRON_SIZE;
    }
    float x = area->x + CRUMB_PADDING;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_home_20_regular", { x, centre - ICON_SIZE / 2, ICON_SIZE, ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    x += ICON_SIZE;
    for (int index = first; index < count; index++) {
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_chevron_right_16_regular", { x, centre - CHEVRON_SIZE / 2, CHEVRON_SIZE, CHEVRON_SIZE },
                                                     TOOLKIT_COLOR_TEXT_TERTIARY });
        x += CHEVRON_SIZE;
        float width = crumbs[index].width < area->x + area->width - x ? crumbs[index].width : area->x + area->width - x;
        toolkit_rectangle_t crumb = { x, area->y + 3, width, area->height - 6 };
        toolkit_next(canvas, &(toolkit_next_t){ crumbs[index].label, 0, TOOLKIT_ROLE_BUTTON });
        uint32_t crumb_state = toolkit_region(canvas, &(toolkit_region_t){ crumb, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
        if (crumb_state & (TOOLKIT_HOVERED | TOOLKIT_FOCUSED)) toolkit_draw_box(canvas, &(toolkit_box_t){ crumb, CONTROL_RADIUS, ROW_HOVER_FILL, NULL, 0, 0 });
        toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ crumbs[index].label, x + CRUMB_PADDING, centre - toolkit_text_line_height(canvas, CRUMB_TEXT_SIZE) / 2,
                                                             CRUMB_TEXT_SIZE, crumb_weight(index, count),
                                                             TOOLKIT_COLOR_TEXT_PRIMARY, width - 2 * CRUMB_PADDING });
        if (crumb_state & TOOLKIT_ACTIVATED) { explorer_navigate(explorer, crumbs[index].path); return; }
        x += width;
    }
}

static void address_row_draw(toolkit_canvas_t *canvas, explorer_t *explorer, float width) {
    const explorer_tab_t *tab = &explorer->tabs[explorer->active_tab];
    float top = TAB_STRIP_HEIGHT + (ADDRESS_ROW_HEIGHT - NAVIGATION_BUTTON) / 2, x = EDGE;
    const tool_button_t buttons[] = {
        { "ic_fluent_arrow_left_20_regular", NULL, "Back", tab->back_count == 0, 0 },
        { "ic_fluent_arrow_right_20_regular", NULL, "Forward", tab->forward_count == 0, 0 },
        { "ic_fluent_arrow_up_20_regular", NULL, "Up", strcmp(tab->path, LISTING_COMPUTER) == 0, 0 },
        { "ic_fluent_arrow_clockwise_20_regular", NULL, "Refresh", 0, 0 },
    };
    for (int index = 0; index < 4; index++, x += NAVIGATION_BUTTON + BUTTON_GAP) {
        if (!tool_button(canvas, &buttons[index], &(toolkit_rectangle_t){ x, top, NAVIGATION_BUTTON, NAVIGATION_BUTTON })) continue;
        if (index == 0) explorer_back(explorer);
        else if (index == 1) explorer_forward(explorer);
        else if (index == 2) explorer_up(explorer);
        else explorer_refresh(explorer);
        return;
    }
    float field_top = TAB_STRIP_HEIGHT + (ADDRESS_ROW_HEIGHT - FIELD_HEIGHT) / 2, search_width = width < 900 ? width * 0.28f : SEARCH_WIDTH;
    toolkit_rectangle_t search = { width - EDGE - search_width, field_top, search_width, FIELD_HEIGHT };
    address_field_draw(canvas, explorer, &(toolkit_rectangle_t){ x + BUTTON_GAP, field_top, search.x - EDGE - x - BUTTON_GAP, FIELD_HEIGHT });
    char placeholder[LISTING_NAME_CAPACITY + 8], name[LISTING_NAME_CAPACITY];
    listing_location_name(explorer->listing.path, explorer->user.home, name, sizeof(name));
    snprintf(placeholder, sizeof(placeholder), "Search %s", name);
    if (explorer->focus_search) { toolkit_focus_next(canvas); explorer->focus_search = 0; }
    toolkit_next(canvas, &(toolkit_next_t){ .name = placeholder });
    if (toolkit_text_field(canvas, &(toolkit_text_field_t){ search, explorer->listing.search, sizeof(explorer->listing.search), placeholder,
                                                            "ic_fluent_search_20_regular", CRUMB_TEXT_SIZE })) {
        listing_arrange(&explorer->listing);
        explorer->scroll = 0;
        explorer->cursor = -1;
    }
}

/* ── Command bar ───────────────────────────────────────────────────────── */

static void separator_draw(toolkit_canvas_t *canvas, float *x, float top) {
    *x += SEPARATOR_GAP;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { *x, top + 6, 1, COMMAND_HEIGHT - 12 }, 0, TOOLKIT_COLOR_STROKE_CONTROL, NULL, 0, 0 });
    *x += 1 + SEPARATOR_GAP;
}

static void menu_open_below(explorer_t *explorer, explorer_menu_t kind, const toolkit_rectangle_t *button) {
    explorer->menu_kind = kind;
    toolkit_menu_open(&explorer->menu, button->x, button->y + button->height + 2);
}

/* Draws the button at x and moves x past it; returns 1 when activated. */
static int command(toolkit_canvas_t *canvas, const tool_button_t *button, float *x, float top) {
    toolkit_rectangle_t area = { *x, top, tool_button_width(canvas, button), COMMAND_HEIGHT };
    *x += area.width + BUTTON_GAP;
    return tool_button(canvas, button, &area);
}

static void trash_commands_draw(toolkit_canvas_t *canvas, explorer_t *explorer, float x, float top) {
    int selected = content_selected_count(explorer) > 0, empty = explorer->listing.count == 0;
    /* Restore with nothing selected restores every item, like Windows' "Restore all items". */
    if (command(canvas, &(tool_button_t){ "ic_fluent_arrow_undo_20_regular", selected ? "Restore" : "Restore all", NULL, empty, 0 }, &x, top)) {
        if (!selected) content_select_all(explorer);
        operations_restore_selected(explorer);
    }
    if (command(canvas, &(tool_button_t){ "ic_fluent_delete_20_regular", "Delete", "Delete for good", !selected, 0 }, &x, top)) explorer->dialog = DIALOG_DELETE_FOR_GOOD;
    separator_draw(canvas, &x, top);
    if (command(canvas, &(tool_button_t){ "ic_fluent_bin_recycle_20_regular", "Empty Recycle Bin", NULL, empty, 0 }, &x, top)) explorer->dialog = DIALOG_EMPTY_TRASH;
}

static void command_row_draw(toolkit_canvas_t *canvas, explorer_t *explorer, float width) {
    float top = TAB_STRIP_HEIGHT + ADDRESS_ROW_HEIGHT + (COMMAND_ROW_HEIGHT - COMMAND_HEIGHT) / 2, x = EDGE;
    if (explorer->listing.kind == LOCATION_TRASH) trash_commands_draw(canvas, explorer, x, top);
    else {
        int writable = operations_writable(explorer), selected = content_selected_count(explorer), folder = explorer->listing.kind == LOCATION_FOLDER;
        tool_button_t new_button = { "ic_fluent_add_20_regular", "New", "New folder or document", !writable, 0 };
        toolkit_rectangle_t new_area = { x, top, tool_button_width(canvas, &new_button), COMMAND_HEIGHT };
        if (command(canvas, &new_button, &x, top)) menu_open_below(explorer, MENU_FOR_NEW, &new_area);
        separator_draw(canvas, &x, top);
        if (command(canvas, &(tool_button_t){ "ic_fluent_cut_20_regular", NULL, "Cut", !selected || !folder, 0 }, &x, top)) operations_clipboard_put(explorer, 1);
        if (command(canvas, &(tool_button_t){ "ic_fluent_copy_20_regular", NULL, "Copy", !selected || !folder, 0 }, &x, top)) operations_clipboard_put(explorer, 0);
        if (command(canvas, &(tool_button_t){ "ic_fluent_clipboard_paste_20_regular", NULL, "Paste", !writable || !operations_clipboard_ready(), 0 }, &x, top))
            operations_paste(explorer);
        if (command(canvas, &(tool_button_t){ "ic_fluent_rename_20_regular", NULL, "Rename", selected != 1 || !folder, 0 }, &x, top)) operations_rename_begin(explorer);
        if (command(canvas, &(tool_button_t){ "ic_fluent_delete_20_regular", NULL, "Move to Recycle Bin", !selected || !folder, 0 }, &x, top))
            operations_trash_selected(explorer);
        separator_draw(canvas, &x, top);
    }
    if (explorer->listing.kind == LOCATION_TRASH) x = width / 2;
    tool_button_t sort = { "ic_fluent_arrow_sort_20_regular", "Sort", NULL, 0, 1 }, view = { "ic_fluent_list_20_regular", "View", NULL, 0, 1 };
    toolkit_rectangle_t sort_area = { x, top, tool_button_width(canvas, &sort), COMMAND_HEIGHT };
    if (command(canvas, &sort, &x, top)) menu_open_below(explorer, MENU_FOR_SORT, &sort_area);
    toolkit_rectangle_t view_area = { x, top, tool_button_width(canvas, &view), COMMAND_HEIGHT };
    if (command(canvas, &view, &x, top)) menu_open_below(explorer, MENU_FOR_VIEW, &view_area);
}

void toolbar_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    float width = toolkit_canvas_width(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, TAB_STRIP_HEIGHT, width, ADDRESS_ROW_HEIGHT + COMMAND_ROW_HEIGHT }, 0, TOOLBAR_FILL, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, HEADER_HEIGHT - 1, width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    address_row_draw(canvas, explorer, width);
    command_row_draw(canvas, explorer, width);
}

/* ── The menus the toolbar opens ───────────────────────────────────────── */

#define CHECK(on) ((on) ? "ic_fluent_checkmark_20_regular" : NULL)

void toolbar_menus_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    listing_t *listing = &explorer->listing;
    if (explorer->menu_kind == MENU_FOR_NEW) {
        static const toolkit_menu_item_t items[] = {
            { "ic_fluent_folder_add_20_regular", "Folder", "Ctrl+Shift+N", 0, 0 },
            { "ic_fluent_document_add_20_regular", "Text document", NULL, 0, 0 },
        };
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &explorer->menu, items, 2 });
        if (chosen >= 0) operations_create(explorer, chosen == 0);
    } else if (explorer->menu_kind == MENU_FOR_SORT) {
        const toolkit_menu_item_t items[] = {
            { CHECK(listing->sort == SORT_NAME), "Name", NULL, 0, 0 }, { CHECK(listing->sort == SORT_MODIFIED), "Date modified", NULL, 0, 0 },
            { CHECK(listing->sort == SORT_TYPE), "Type", NULL, 0, 0 }, { CHECK(listing->sort == SORT_SIZE), "Size", NULL, 0, 0 },
            { CHECK(!listing->descending), "Ascending", NULL, 1, 0 }, { CHECK(listing->descending), "Descending", NULL, 0, 0 },
        };
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &explorer->menu, items, 6 });
        if (chosen < 0) return;
        if (chosen < 4) listing->sort = (sort_key_t)chosen;
        else listing->descending = chosen == 5;
        listing_arrange(listing);
    } else if (explorer->menu_kind == MENU_FOR_VIEW) {
        const toolkit_menu_item_t items[] = {
            { CHECK(explorer->view == VIEW_DETAILS), "Details", NULL, 0, 0 }, { CHECK(explorer->view == VIEW_GRID), "Large icons", NULL, 0, 0 },
        };
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &explorer->menu, items, 2 });
        if (chosen >= 0) { explorer->view = chosen == 0 ? VIEW_DETAILS : VIEW_GRID; explorer->scroll = 0; }
    }
}
