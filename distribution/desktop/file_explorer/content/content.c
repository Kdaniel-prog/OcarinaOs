/* distribution/desktop/file_explorer/content/content.c — the folder cards and file table (Details), the tiles (Large icons), selection and the item menus. */
#include "file_explorer/file_explorer.h"
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define PADDING             24.0f
#define SECTION_GAP         20.0f
#define SECTION_HEADER      36.0f
#define SECTION_TEXT_SIZE   16.0f
#define COUNT_TEXT_SIZE     12.8f
#define CARD_MINIMUM_WIDTH  210.0f
#define CARD_HEIGHT         72.0f
#define DRIVE_CARD_HEIGHT   92.0f
#define CARD_GAP            12.0f
#define CARD_ICON_SIZE      40.0f
#define CARD_PADDING        18.0f
#define CARD_RADIUS         6.0f
#define NAME_TEXT_SIZE      14.0f
#define DETAIL_TEXT_SIZE    12.8f
#define COLUMN_HEADER       34.0f
#define ROW_HEIGHT          38.0f
#define ROW_ICON_SIZE       20.0f
#define CELL_PADDING        10.0f
#define TILE_WIDTH          116.0f
#define TILE_HEIGHT         124.0f
#define TILE_ICON_SIZE      56.0f
#define BADGE_HEIGHT        22.0f
#define BADGE_TEXT_SIZE     12.0f
#define BADGE_DOT           6.0f
#define USAGE_HEIGHT        6.0f
#define CARD_FILL           0x0AFFFFFFu
#define CARD_HOVER_FILL     0x12FFFFFFu
#define WINDOWS_BADGE_TEXT  0xFF60CDFFu
#define WINDOWS_BADGE_FILL  0x264CC2FFu
#define LINUX_BADGE_TEXT    0xFFFFD866u
#define LINUX_BADGE_FILL    0x26FFD866u
#define COLUMN_LIMIT        5

/* ── Selection ─────────────────────────────────────────────────────────── */

static listing_entry_t *visible_entry(explorer_t *explorer, int index) {
    return &explorer->listing.entries[explorer->listing.visible[index]];
}

int content_selected_count(const explorer_t *explorer) {
    int count = 0;
    for (int index = 0; index < explorer->listing.count; index++) count += explorer->listing.entries[index].selected;
    return count;
}

static void selection_clear(explorer_t *explorer) {
    for (int index = 0; index < explorer->listing.count; index++) explorer->listing.entries[index].selected = 0;
}

void content_select_all(explorer_t *explorer) {
    for (int index = 0; index < explorer->listing.visible_count; index++) visible_entry(explorer, index)->selected = 1;
}

static void range_select(explorer_t *explorer, int from, int to) {
    if (from > to) { int swap = from; from = to; to = swap; }
    for (int index = from; index <= to; index++) visible_entry(explorer, index)->selected = 1;
}

/* A click: Ctrl adds or removes one item, Shift selects from the anchor, otherwise only this item. */
static void entry_clicked(explorer_t *explorer, int index, uint32_t modifiers) {
    if (modifiers & TOOLKIT_MODIFIER_CONTROL) {
        visible_entry(explorer, index)->selected ^= 1;
        explorer->anchor = index;
    } else if ((modifiers & TOOLKIT_MODIFIER_SHIFT) && explorer->anchor >= 0) {
        selection_clear(explorer);
        range_select(explorer, explorer->anchor, index);
    } else {
        selection_clear(explorer);
        visible_entry(explorer, index)->selected = 1;
        explorer->anchor = index;
    }
    explorer->cursor = index;
}

static void cursor_announce(explorer_t *explorer) {
    const listing_entry_t *entry = visible_entry(explorer, explorer->cursor);
    char spoken[LISTING_NAME_CAPACITY + 48];
    snprintf(spoken, sizeof(spoken), "%s, %s%s", entry->name, entry->type.name, entry->selected ? ", selected" : "");
    toolkit_speak_focus_name(explorer->window, spoken);
}

/* ── Layout: rows and columns of the current view ──────────────────────── */

typedef struct {
    toolkit_rectangle_t area;              /* the content area */
    float  inner_x, inner_width;           /* inside the padding */
    int    card_columns;
    float  card_width, card_height;
    int    cards;                          /* folder or drive cards before the table */
    float  cards_top, table_top;           /* in content coordinates, before scrolling */
    int    tile_columns;
    float  height;                         /* everything, for the scroll limit */
} layout_t;

static void layout_compute(const explorer_t *explorer, const toolkit_rectangle_t *area, layout_t *layout) {
    const listing_t *listing = &explorer->listing;
    layout->area = *area;
    layout->inner_x = area->x + PADDING;
    layout->inner_width = area->width - 2 * PADDING;
    layout->card_columns = (int)((layout->inner_width + CARD_GAP) / (CARD_MINIMUM_WIDTH + CARD_GAP));
    if (layout->card_columns < 1) layout->card_columns = 1;
    layout->card_width = (layout->inner_width - CARD_GAP * (float)(layout->card_columns - 1)) / (float)layout->card_columns;
    layout->tile_columns = (int)(layout->inner_width / TILE_WIDTH);
    if (layout->tile_columns < 1) layout->tile_columns = 1;
    int computer = listing->kind == LOCATION_COMPUTER;
    layout->card_height = computer ? DRIVE_CARD_HEIGHT : CARD_HEIGHT;
    layout->cards = computer ? listing->visible_count : listing->kind == LOCATION_FOLDER ? listing->folder_count : 0;
    if (explorer->view == VIEW_GRID && !computer) {
        int rows = (listing->visible_count + layout->tile_columns - 1) / layout->tile_columns;
        layout->cards = 0;
        layout->cards_top = layout->table_top = PADDING;
        layout->height = 2 * PADDING + (float)rows * TILE_HEIGHT;
        return;
    }
    float y = PADDING;
    layout->cards_top = y + SECTION_HEADER;
    if (layout->cards) {
        int rows = (layout->cards + layout->card_columns - 1) / layout->card_columns;
        y += SECTION_HEADER + (float)rows * (layout->card_height + CARD_GAP) + SECTION_GAP - CARD_GAP;
    }
    layout->table_top = y;
    int rows = listing->visible_count - layout->cards;
    if (rows > 0) y += SECTION_HEADER + COLUMN_HEADER + (float)rows * ROW_HEIGHT;
    layout->height = y + PADDING;
}

/* Where an entry sits on screen, for the cursor ring and keeping the cursor in view. */
static toolkit_rectangle_t entry_area(const explorer_t *explorer, const layout_t *layout, int index) {
    float top = layout->area.y - explorer->scroll;
    if (explorer->view == VIEW_GRID && explorer->listing.kind != LOCATION_COMPUTER)
        return (toolkit_rectangle_t){ layout->inner_x + (float)(index % layout->tile_columns) * TILE_WIDTH,
                                      top + layout->table_top + (float)(index / layout->tile_columns) * TILE_HEIGHT, TILE_WIDTH, TILE_HEIGHT };
    if (index < layout->cards)
        return (toolkit_rectangle_t){ layout->inner_x + (float)(index % layout->card_columns) * (layout->card_width + CARD_GAP),
                                      top + layout->cards_top + (float)(index / layout->card_columns) * (layout->card_height + CARD_GAP),
                                      layout->card_width, layout->card_height };
    return (toolkit_rectangle_t){ layout->inner_x, top + layout->table_top + SECTION_HEADER + COLUMN_HEADER + (float)(index - layout->cards) * ROW_HEIGHT,
                                  layout->inner_width, ROW_HEIGHT };
}

/* ── Pieces ────────────────────────────────────────────────────────────── */

typedef struct {
    int      index;                        /* the visible entry clicked in this frame, -1: none */
    uint32_t state;
} click_t;

static void click_note(click_t *click, int index, uint32_t state) {
    if (state & (TOOLKIT_ACTIVATED | TOOLKIT_SECONDARY)) { click->index = index; click->state = state; }
}

static void entry_background(toolkit_canvas_t *canvas, const listing_entry_t *entry, const toolkit_rectangle_t *area, uint32_t state, float radius) {
    toolkit_color_t fill = entry->selected ? ROW_SELECTED_FILL : (state & TOOLKIT_HOVERED) ? CARD_HOVER_FILL : radius > CONTROL_RADIUS ? CARD_FILL : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, radius, fill, NULL, entry->selected ? 0x334CC2FFu : 0, 1 });
}

static void section_header(toolkit_canvas_t *canvas, const layout_t *layout, float y, const char *title, int count) {
    toolkit_text_t text = { title, layout->inner_x, y + (SECTION_HEADER - toolkit_text_line_height(canvas, SECTION_TEXT_SIZE)) / 2, SECTION_TEXT_SIZE,
                            TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_draw_text(canvas, &text);
    if (count < 0) return;
    char items[32];
    snprintf(items, sizeof(items), "%d %s", count, count == 1 ? "item" : "items");
    toolkit_draw_text(canvas, &(toolkit_text_t){ items, text.x + toolkit_text_width(canvas, &text) + 8, y + (SECTION_HEADER - toolkit_text_line_height(canvas, COUNT_TEXT_SIZE)) / 2,
                                                 COUNT_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_TERTIARY, 0 });
}

static void rename_field(toolkit_canvas_t *canvas, explorer_t *explorer, const toolkit_rectangle_t *area) {
    toolkit_focus_next(canvas);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "New name" });
    toolkit_text_field(canvas, &(toolkit_text_field_t){ *area, explorer->new_name, sizeof(explorer->new_name), NULL, NULL, NAME_TEXT_SIZE });
}

/* The entry's name, or the rename field over it. */
static void name_draw(toolkit_canvas_t *canvas, explorer_t *explorer, int index, const toolkit_text_t *text) {
    if (explorer->listing.visible[index] == explorer->renaming) {
        float height = toolkit_text_line_height(canvas, text->size) + 10;
        rename_field(canvas, explorer, &(toolkit_rectangle_t){ text->x - 6, text->y - 5, text->maximum_width + 12, height });
        return;
    }
    toolkit_draw_text_fitted(canvas, text);
}

static void card_draw(toolkit_canvas_t *canvas, explorer_t *explorer, int index, const toolkit_rectangle_t *area, click_t *click) {
    listing_entry_t *entry = visible_entry(explorer, index);
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, 0, NULL, 0 });
    click_note(click, index, state);
    entry_background(canvas, entry, area, state, CARD_RADIUS);
    float x = area->x + CARD_PADDING, text_x = x + CARD_ICON_SIZE + CARD_PADDING * 0.75f, text_width = area->x + area->width - CARD_PADDING - text_x;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ entry->type.icon, { x, area->y + (area->height - CARD_ICON_SIZE) / 2, CARD_ICON_SIZE, CARD_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    float name_height = toolkit_text_line_height(canvas, NAME_TEXT_SIZE), detail_height = toolkit_text_line_height(canvas, DETAIL_TEXT_SIZE);
    int drive = explorer->listing.kind == LOCATION_COMPUTER;
    float block = name_height + detail_height + (drive ? USAGE_HEIGHT + 8 : 0), y = area->y + (area->height - block) / 2;
    name_draw(canvas, explorer, index, &(toolkit_text_t){ entry->name, text_x, y, NAME_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width });
    char detail[96];
    if (drive) {
        char free_text[24], total_text[24];
        size_text(entry->free_bytes, free_text, sizeof(free_text));
        size_text(entry->capacity, total_text, sizeof(total_text));
        snprintf(detail, sizeof(detail), "%s free of %s", free_text, total_text);
        float share = entry->capacity ? 1.0f - (float)entry->free_bytes / (float)entry->capacity : 0;
        toolkit_rectangle_t track = { text_x, y + name_height + 4, text_width, USAGE_HEIGHT };
        toolkit_draw_box(canvas, &(toolkit_box_t){ track, USAGE_HEIGHT / 2, 0x33FFFFFFu, NULL, 0, 0 });
        toolkit_draw_box(canvas, &(toolkit_box_t){ { track.x, track.y, track.width * share, track.height }, USAGE_HEIGHT / 2, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
        y += USAGE_HEIGHT + 8;
    } else {
        int children = listing_children(entry);
        snprintf(detail, sizeof(detail), "%d %s", children, children == 1 ? "item" : "items");
    }
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ detail, text_x, y + name_height, DETAIL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, text_width });
}

/* ── The file table ────────────────────────────────────────────────────── */

typedef enum { COLUMN_NAME, COLUMN_MODIFIED, COLUMN_TYPE, COLUMN_RUNS_AS, COLUMN_SIZE, COLUMN_ORIGINAL } column_t;

typedef struct {
    column_t kind;
    float    x, width;
} column_box_t;

/* Name takes what is left; Runs as, then Type, go first on a narrow window. */
static int columns_lay_out(const explorer_t *explorer, const layout_t *layout, column_box_t *columns) {
    int trash = explorer->listing.kind == LOCATION_TRASH;
    column_t kinds[COLUMN_LIMIT] = { COLUMN_NAME, trash ? COLUMN_ORIGINAL : COLUMN_MODIFIED, trash ? COLUMN_MODIFIED : COLUMN_TYPE, COLUMN_RUNS_AS, COLUMN_SIZE };
    float widths[COLUMN_LIMIT] = { 0, trash ? 240.0f : 170.0f, trash ? 170.0f : 130.0f, 120.0f, 96.0f };
    int count = COLUMN_LIMIT;
    if (trash) { kinds[3] = COLUMN_SIZE; widths[3] = 96.0f; count = 4; }
    float fixed = 0;
    for (int index = 1; index < count; index++) fixed += widths[index];
    while (count > 2 && layout->inner_width - fixed < 200.0f) {
        int drop = count - 2;                       /* the column before Size */
        fixed -= widths[drop];
        kinds[drop] = kinds[count - 1];
        widths[drop] = widths[count - 1];
        count--;
    }
    float x = layout->inner_x;
    for (int index = 0; index < count; index++) {
        columns[index] = (column_box_t){ kinds[index], x, index == 0 ? layout->inner_width - fixed : widths[index] };
        x += columns[index].width;
    }
    return count;
}

static const char *column_title(column_t kind, int trash) {
    static const char *const titles[] = { "Name", "Date modified", "Type", "Runs as", "Size", "Original location" };
    return kind == COLUMN_MODIFIED && trash ? "Date deleted" : titles[kind];
}

static void column_headers_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const column_box_t *columns, int count, float y) {
    static const sort_key_t sorts[] = { SORT_NAME, SORT_MODIFIED, SORT_TYPE, SORT_TYPE, SORT_SIZE, SORT_NAME };
    listing_t *listing = &explorer->listing;
    int trash = listing->kind == LOCATION_TRASH;
    for (int index = 0; index < count; index++) {
        const column_box_t *column = &columns[index];
        toolkit_rectangle_t area = { column->x, y, column->width, COLUMN_HEADER };
        int sortable = column->kind != COLUMN_RUNS_AS && column->kind != COLUMN_ORIGINAL, sorted = sortable && listing->sort == sorts[column->kind];
        char name[48];
        snprintf(name, sizeof(name), "Sort by %s", column_title(column->kind, trash));
        toolkit_next(canvas, &(toolkit_next_t){ name, 0, TOOLKIT_ROLE_BUTTON });
        uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ area, sortable ? TOOLKIT_REGION_FOCUSABLE : TOOLKIT_REGION_DISABLED, NULL, 0 });
        if (state & TOOLKIT_HOVERED) toolkit_draw_box(canvas, &(toolkit_box_t){ area, CONTROL_RADIUS, ROW_HOVER_FILL, NULL, 0, 0 });
        toolkit_text_t text = { column_title(column->kind, trash), 0, y + (COLUMN_HEADER - toolkit_text_line_height(canvas, DETAIL_TEXT_SIZE)) / 2, DETAIL_TEXT_SIZE,
                                TOOLKIT_WEIGHT_REGULAR, sorted ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
        float width = toolkit_text_width(canvas, &text);
        text.x = column->kind == COLUMN_SIZE ? area.x + area.width - CELL_PADDING - width : area.x + CELL_PADDING;
        toolkit_draw_text(canvas, &text);
        if (sorted)
            toolkit_draw_icon(canvas, &(toolkit_icon_t){ listing->descending ? "ic_fluent_chevron_down_16_regular" : "ic_fluent_chevron_up_16_regular",
                                                         { column->kind == COLUMN_SIZE ? text.x - 18 : text.x + width + 4, y + (COLUMN_HEADER - 14) / 2, 14, 14 },
                                                         TOOLKIT_COLOR_TEXT_SECONDARY });
        if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &area, CONTROL_RADIUS);
        if (!(state & TOOLKIT_ACTIVATED)) continue;
        if (sorted) listing->descending = !listing->descending;
        else { listing->sort = sorts[column->kind]; listing->descending = 0; }
        listing_arrange(listing);
    }
    toolkit_draw_box(canvas, &(toolkit_box_t){ { columns[0].x, y + COLUMN_HEADER - 1, columns[count - 1].x + columns[count - 1].width - columns[0].x, 1 }, 0,
                                               TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
}

static void badge_draw(toolkit_canvas_t *canvas, runs_as_t runs_as, float x, float centre) {
    const char *label = runs_as == RUNS_AS_WINDOWS ? "Windows" : "Linux";
    toolkit_color_t color = runs_as == RUNS_AS_WINDOWS ? WINDOWS_BADGE_TEXT : LINUX_BADGE_TEXT;
    toolkit_text_t text = { label, 0, centre - toolkit_text_line_height(canvas, BADGE_TEXT_SIZE) / 2, BADGE_TEXT_SIZE, TOOLKIT_WEIGHT_MEDIUM, color, 0 };
    float width = toolkit_text_width(canvas, &text) + BADGE_DOT + 22;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, centre - BADGE_HEIGHT / 2, width, BADGE_HEIGHT }, BADGE_HEIGHT / 2,
                                               runs_as == RUNS_AS_WINDOWS ? WINDOWS_BADGE_FILL : LINUX_BADGE_FILL, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x + 8, centre - BADGE_DOT / 2, BADGE_DOT, BADGE_DOT }, BADGE_DOT / 2, color, NULL, 0, 0 });
    text.x = x + 8 + BADGE_DOT + 6;
    toolkit_draw_text(canvas, &text);
}

static void cell_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const listing_entry_t *entry, const column_box_t *column, float centre) {
    char text[LISTING_PATH_CAPACITY];
    text[0] = 0;
    if (column->kind == COLUMN_RUNS_AS) {
        if (entry->runs_as != RUNS_AS_NONE) { badge_draw(canvas, entry->runs_as, column->x + CELL_PADDING, centre); return; }
        snprintf(text, sizeof(text), "\u2014");
    } else if (column->kind == COLUMN_MODIFIED) {
        struct tm local;
        char date[32], clock[16];
        localtime_r(&entry->modified, &local);
        clock_format_date(&explorer->clock, &local, date, sizeof(date));
        clock_format_time(&explorer->clock, &local, clock, sizeof(clock));
        snprintf(text, sizeof(text), "%s %s", date, clock);
    } else if (column->kind == COLUMN_TYPE) snprintf(text, sizeof(text), "%s", entry->type.name);
    else if (column->kind == COLUMN_ORIGINAL) {
        const char *slash = strrchr(entry->trash.original, '/');
        snprintf(text, sizeof(text), "%.*s", slash && slash != entry->trash.original ? (int)(slash - entry->trash.original) : 1, entry->trash.original);
    } else if (column->kind == COLUMN_SIZE && !entry->is_directory) size_text((uint64_t)entry->size, text, sizeof(text));
    toolkit_text_t style = { text, column->x + CELL_PADDING, centre - toolkit_text_line_height(canvas, NAME_TEXT_SIZE) / 2, NAME_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                             TOOLKIT_COLOR_TEXT_SECONDARY, column->width - 2 * CELL_PADDING };
    if (column->kind == COLUMN_SIZE) {
        toolkit_text_t measured = style;
        measured.maximum_width = 0;
        style.x = column->x + column->width - CELL_PADDING - toolkit_text_width(canvas, &measured);
    }
    toolkit_draw_text_fitted(canvas, &style);
}

static void row_draw(toolkit_canvas_t *canvas, explorer_t *explorer, int index, const column_box_t *columns, int count, const toolkit_rectangle_t *area, click_t *click) {
    listing_entry_t *entry = visible_entry(explorer, index);
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, 0, NULL, 0 });
    click_note(click, index, state);
    entry_background(canvas, entry, area, state, CONTROL_RADIUS);
    float centre = area->y + area->height / 2, x = columns[0].x + CELL_PADDING;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ entry->type.icon, { x, centre - ROW_ICON_SIZE / 2, ROW_ICON_SIZE, ROW_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    x += ROW_ICON_SIZE + CELL_PADDING;
    name_draw(canvas, explorer, index, &(toolkit_text_t){ entry->name, x, centre - toolkit_text_line_height(canvas, NAME_TEXT_SIZE) / 2, NAME_TEXT_SIZE,
                                                           TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, columns[0].x + columns[0].width - CELL_PADDING - x });
    for (int column = 1; column < count; column++) cell_draw(canvas, explorer, entry, &columns[column], centre);
}

static void table_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const layout_t *layout, click_t *click) {
    int rows = explorer->listing.visible_count - layout->cards;
    if (rows <= 0) return;
    float top = layout->area.y - explorer->scroll + layout->table_top;
    int trash = explorer->listing.kind == LOCATION_TRASH;
    section_header(canvas, layout, top, trash ? "Deleted items" : "Files", layout->cards ? rows : -1);
    column_box_t columns[COLUMN_LIMIT];
    int count = columns_lay_out(explorer, layout, columns);
    column_headers_draw(canvas, explorer, columns, count, top + SECTION_HEADER);
    float first_row_y = top + SECTION_HEADER + COLUMN_HEADER;
    int first = (int)((layout->area.y - first_row_y) / ROW_HEIGHT), last = (int)((layout->area.y + layout->area.height - first_row_y) / ROW_HEIGHT) + 1;
    first = first < 0 ? 0 : first;
    last = last > rows ? rows : last;
    for (int row = first; row < last; row++)
        row_draw(canvas, explorer, layout->cards + row, columns, count, &(toolkit_rectangle_t){ layout->inner_x, first_row_y + (float)row * ROW_HEIGHT,
                                                                                                layout->inner_width, ROW_HEIGHT }, click);
}

static void cards_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const layout_t *layout, click_t *click) {
    if (!layout->cards) return;
    int computer = explorer->listing.kind == LOCATION_COMPUTER;
    section_header(canvas, layout, layout->area.y - explorer->scroll + PADDING, computer ? "Devices and drives" : "Folders", layout->cards);
    for (int index = 0; index < layout->cards; index++) {
        toolkit_rectangle_t area = entry_area(explorer, layout, index);
        if (area.y + area.height < layout->area.y || area.y > layout->area.y + layout->area.height) continue;
        card_draw(canvas, explorer, index, &area, click);
    }
}

static void tiles_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const layout_t *layout, click_t *click) {
    for (int index = 0; index < explorer->listing.visible_count; index++) {
        toolkit_rectangle_t area = entry_area(explorer, layout, index);
        if (area.y + area.height < layout->area.y || area.y > layout->area.y + layout->area.height) continue;
        listing_entry_t *entry = visible_entry(explorer, index);
        uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ area, 0, NULL, 0 });
        click_note(click, index, state);
        entry_background(canvas, entry, &area, state, CONTROL_RADIUS);
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ entry->type.icon, { area.x + (area.width - TILE_ICON_SIZE) / 2, area.y + 12, TILE_ICON_SIZE, TILE_ICON_SIZE },
                                                     TOOLKIT_COLOR_TEXT_PRIMARY });
        toolkit_text_t label = { entry->name, area.x + 6, area.y + 20 + TILE_ICON_SIZE, DETAIL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, area.width - 12 };
        toolkit_text_t measured = label;
        measured.maximum_width = 0;
        float width = toolkit_text_width(canvas, &measured);
        if (width < label.maximum_width) label.x = area.x + (area.width - width) / 2;
        name_draw(canvas, explorer, index, &label);
    }
}

static void empty_message_draw(toolkit_canvas_t *canvas, const explorer_t *explorer, const toolkit_rectangle_t *area) {
    char message[160];
    if (explorer->listing.error) snprintf(message, sizeof(message), "This location cannot be opened: %s.", strerror(explorer->listing.error));
    else if (explorer->listing.search[0]) snprintf(message, sizeof(message), "No items match your search.");
    else if (explorer->listing.kind == LOCATION_TRASH) snprintf(message, sizeof(message), "The Recycle Bin is empty.");
    else snprintf(message, sizeof(message), "This folder is empty.");
    toolkit_text_t text = { message, 0, area->y + PADDING * 2, NAME_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, area->width - 2 * PADDING };
    float width = toolkit_text_width(canvas, &(toolkit_text_t){ message, 0, 0, NAME_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, 0, 0 });
    text.x = area->x + (width < text.maximum_width ? (area->width - width) / 2 : PADDING);
    toolkit_draw_text(canvas, &text);
}

/* ── The content area ──────────────────────────────────────────────────── */

static void menu_open_at_pointer(toolkit_canvas_t *canvas, explorer_t *explorer, explorer_menu_t kind, const toolkit_rectangle_t *fallback) {
    float x, y;
    toolkit_pointer_position(canvas, &x, &y);
    if (x < 0) { x = fallback->x + fallback->width / 2; y = fallback->y + fallback->height / 2; }
    explorer->menu_kind = kind;
    toolkit_menu_open(&explorer->menu, x, y);
}

static void click_apply(toolkit_canvas_t *canvas, explorer_t *explorer, const layout_t *layout, const click_t *click) {
    if (explorer->renaming >= 0) operations_rename_finish(explorer);
    explorer->focus_content = 1;
    if (click->state & TOOLKIT_SECONDARY) {
        if (!visible_entry(explorer, click->index)->selected) entry_clicked(explorer, click->index, 0);
        explorer->cursor = click->index;
        toolkit_rectangle_t area = entry_area(explorer, layout, click->index);
        menu_open_at_pointer(canvas, explorer, MENU_FOR_ITEM, &area);
        return;
    }
    entry_clicked(explorer, click->index, toolkit_modifiers(canvas));
    if (click->state & TOOLKIT_DOUBLE) operations_open(explorer, visible_entry(explorer, click->index));
}

/* Scrolls the least so the cursor's entry is in view. */
static void cursor_follow(explorer_t *explorer, const layout_t *layout) {
    if (explorer->cursor < 0) return;
    toolkit_rectangle_t area = entry_area(explorer, layout, explorer->cursor);
    if (area.y < layout->area.y) explorer->scroll -= layout->area.y - area.y;
    else if (area.y + area.height > layout->area.y + layout->area.height) explorer->scroll += area.y + area.height - layout->area.y - layout->area.height;
}

void content_draw(toolkit_canvas_t *canvas, explorer_t *explorer, const toolkit_rectangle_t *area) {
    layout_t layout;
    layout_compute(explorer, area, &layout);
    int tiles = explorer->view == VIEW_GRID && explorer->listing.kind != LOCATION_COMPUTER;
    explorer->drawn_columns = tiles ? layout.tile_columns : layout.card_columns;
    explorer->drawn_cards = tiles ? explorer->listing.visible_count : layout.cards;
    if (explorer->focus_content) { toolkit_focus_next(canvas); explorer->focus_content = 0; }
    char name[LISTING_NAME_CAPACITY + 32], location[LISTING_NAME_CAPACITY];
    listing_location_name(explorer->listing.path, explorer->user.home, location, sizeof(location));
    snprintf(name, sizeof(name), "%s, %d items", location, explorer->listing.visible_count);
    toolkit_next(canvas, &(toolkit_next_t){ .name = name });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, &explorer->scroll, 0 });
    float limit = layout.height > area->height ? layout.height - area->height : 0;
    explorer->scroll = explorer->scroll < 0 ? 0 : explorer->scroll > limit ? limit : explorer->scroll;
    if ((state & TOOLKIT_ACTIVATED) && (state & TOOLKIT_FOCUSED)) { operations_open_selected(explorer); return; }   /* Enter on the list */
    if (state & TOOLKIT_ACTIVATED) { if (explorer->renaming >= 0) operations_rename_finish(explorer); selection_clear(explorer); explorer->cursor = -1; }
    if (state & TOOLKIT_SECONDARY) {
        if ((state & TOOLKIT_FOCUSED) && content_selected_count(explorer)) menu_open_at_pointer(canvas, explorer, MENU_FOR_ITEM, area);
        else { selection_clear(explorer); menu_open_at_pointer(canvas, explorer, MENU_FOR_BACKGROUND, area); }
    }
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, area);
    click_t click = { -1, 0 };
    if (explorer->listing.visible_count == 0) empty_message_draw(canvas, explorer, area);
    else if (explorer->view == VIEW_GRID && explorer->listing.kind != LOCATION_COMPUTER) tiles_draw(canvas, explorer, &layout, &click);
    else { cards_draw(canvas, explorer, &layout, &click); table_draw(canvas, explorer, &layout, &click); }
    if ((state & TOOLKIT_FOCUSED) && explorer->cursor >= 0 && explorer->cursor < explorer->listing.visible_count) {
        toolkit_rectangle_t ring = entry_area(explorer, &layout, explorer->cursor);
        toolkit_draw_focus_ring(canvas, &ring, CONTROL_RADIUS);
    }
    toolkit_clip_restore(canvas, &saved);
    if (click.index >= 0) click_apply(canvas, explorer, &layout, &click);
    else cursor_follow(explorer, &layout);
}

/* ── Keys ──────────────────────────────────────────────────────────────── */

/* How many visible entries one step of an arrow key crosses: a row of cards or tiles, or one table row. */
static int arrow_step(const explorer_t *explorer, uint32_t keysym) {
    if (keysym == XKB_KEY_Left) return -1;
    if (keysym == XKB_KEY_Right) return 1;
    int rows_of_cards = explorer->cursor >= 0 && explorer->cursor < explorer->drawn_cards;
    int step = rows_of_cards ? explorer->drawn_columns : 1;
    return keysym == XKB_KEY_Up ? -step : step;
}

int content_key(explorer_t *explorer, const toolkit_key_t *key) {
    int count = explorer->listing.visible_count, target;
    if (count == 0) return 0;
    switch (key->keysym) {
    case XKB_KEY_Up: case XKB_KEY_Down: case XKB_KEY_Left: case XKB_KEY_Right:
        target = explorer->cursor < 0 ? 0 : explorer->cursor + arrow_step(explorer, key->keysym);
        break;
    case XKB_KEY_Home: target = 0; break;
    case XKB_KEY_End: target = count - 1; break;
    case XKB_KEY_Page_Up: target = explorer->cursor - 10; break;
    case XKB_KEY_Page_Down: target = explorer->cursor + 10; break;
    default: return 0;
    }
    target = target < 0 ? 0 : target >= count ? count - 1 : target;
    if (!key->control) entry_clicked(explorer, target, key->shift ? TOOLKIT_MODIFIER_SHIFT : 0);
    explorer->cursor = target;
    cursor_announce(explorer);
    return 1;
}

/* ── Item and background menus ─────────────────────────────────────────── */

static void item_menu_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    int single = content_selected_count(explorer) == 1;
    if (explorer->listing.kind == LOCATION_TRASH) {
        const toolkit_menu_item_t items[] = {
            { "ic_fluent_arrow_undo_20_regular", "Restore", NULL, 0, 0 }, { "ic_fluent_delete_20_regular", "Delete for good", "Del", 0, 0 },
            { "ic_fluent_info_20_regular", "Properties", "Alt+Enter", 1, !single },
        };
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &explorer->menu, items, 3 });
        if (chosen == 0) operations_restore_selected(explorer);
        else if (chosen == 1) explorer->dialog = DIALOG_DELETE_FOR_GOOD;
        else if (chosen == 2) { explorer->dialog = DIALOG_PROPERTIES; explorer->dialog_entry = explorer->listing.visible[explorer->cursor]; }
        return;
    }
    int folder = explorer->listing.kind == LOCATION_FOLDER;
    const toolkit_menu_item_t items[] = {
        { "ic_fluent_open_20_regular", "Open", "Enter", 0, 0 },
        { "ic_fluent_cut_20_regular", "Cut", "Ctrl+X", 1, !folder }, { "ic_fluent_copy_20_regular", "Copy", "Ctrl+C", 0, !folder },
        { "ic_fluent_rename_20_regular", "Rename", "F2", 0, !folder || !single }, { "ic_fluent_bin_recycle_20_regular", "Move to Recycle Bin", "Del", 0, !folder },
        { "ic_fluent_info_20_regular", "Properties", "Alt+Enter", 1, !single },
    };
    int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &explorer->menu, items, 6 });
    if (chosen == 0) operations_open_selected(explorer);
    else if (chosen == 1 || chosen == 2) operations_clipboard_put(explorer, chosen == 1);
    else if (chosen == 3) operations_rename_begin(explorer);
    else if (chosen == 4) operations_trash_selected(explorer);
    else if (chosen == 5) { explorer->dialog = DIALOG_PROPERTIES; explorer->dialog_entry = explorer->listing.visible[explorer->cursor]; }
}

static void background_menu_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    if (explorer->listing.kind == LOCATION_TRASH) {
        const toolkit_menu_item_t items[] = {
            { "ic_fluent_bin_recycle_20_regular", "Empty Recycle Bin", NULL, 0, explorer->listing.count == 0 },
            { "ic_fluent_arrow_clockwise_20_regular", "Refresh", "F5", 1, 0 },
        };
        int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &explorer->menu, items, 2 });
        if (chosen == 0) explorer->dialog = DIALOG_EMPTY_TRASH;
        else if (chosen == 1) explorer_refresh(explorer);
        return;
    }
    int writable = operations_writable(explorer);
    const toolkit_menu_item_t items[] = {
        { "ic_fluent_folder_add_20_regular", "New folder", "Ctrl+Shift+N", 0, !writable },
        { "ic_fluent_document_add_20_regular", "New text document", NULL, 0, !writable },
        { "ic_fluent_clipboard_paste_20_regular", "Paste", "Ctrl+V", 1, !writable || !operations_clipboard_ready() },
        { "ic_fluent_arrow_clockwise_20_regular", "Refresh", "F5", 1, 0 },
    };
    int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &explorer->menu, items, 4 });
    if (chosen == 0 || chosen == 1) operations_create(explorer, chosen == 0);
    else if (chosen == 2) operations_paste(explorer);
    else if (chosen == 3) explorer_refresh(explorer);
}

void content_menu_draw(toolkit_canvas_t *canvas, explorer_t *explorer) {
    if (explorer->menu_kind == MENU_FOR_ITEM && explorer->cursor >= 0) item_menu_draw(canvas, explorer);
    else if (explorer->menu_kind == MENU_FOR_BACKGROUND) background_menu_draw(canvas, explorer);
}
