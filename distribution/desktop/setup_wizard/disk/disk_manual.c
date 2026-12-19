/* distribution/desktop/setup_wizard/disk/disk_manual.c — the partition editor of the Disk page (docs/design/setup-disk-manual-mockup.png). */
#include "disk_page.h"
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define TOOLBAR_GAP         16.0f
#define TOOLBAR_BOTTOM      14.0f
#define TAB_HEIGHT          48.0f
#define TAB_PADDING_X       18.0f
#define TAB_TEXT_SIZE       15.0f
#define TAB_ICON_SIZE       18.0f
#define TAB_ICON_GAP        10.0f
#define ACTION_HEIGHT       48.0f
#define ACTION_GAP          8.0f
#define ACTION_PADDING_X    14.0f
#define ACTION_TEXT_SIZE    15.0f
#define ACTION_ICON_SIZE    18.0f
#define ACTION_ICON_GAP     8.0f
#define ACTION_RADIUS       6.0f
#define BAR_HEIGHT          64.0f
#define TABLE_TOP           14.0f
#define HEADER_SIZE         14.0f
#define HEADER_BOTTOM       6.0f
#define ROW_HEIGHT          54.0f
#define ROW_GAP             2.0f
#define ROW_RADIUS          6.0f
#define CELL_PADDING_X      16.0f
#define CELL_TEXT_SIZE      15.0f
#define CELL_DETAIL_SIZE    12.8f
#define SWATCH_SIZE         14.0f
#define SWATCH_RADIUS       4.0f
#define SWATCH_GAP          12.0f
#define MOUNT_HEIGHT        40.0f
#define MOUNT_MISSING_COLOR 0xFFFFD666u
#define WARNING_TOP         12.0f
#define WARNING_PADDING_X   18.0f
#define WARNING_PADDING_Y   14.0f
#define WARNING_RADIUS      10.0f
#define WARNING_FILL        0x1AFFC400u   /* rgba(255, 196, 0, 0.1) */
#define WARNING_STROKE      0x80FFC400u
#define WARNING_ICON        28.0f
#define WARNING_GAP         14.0f
#define WARNING_TITLE_SIZE  16.0f
#define WARNING_TEXT_SIZE   14.0f
#define COLUMN_COUNT        6
#define ROW_LIMIT           (2 * SETUP_PARTITION_LIMIT + 1)
#define ACTION_COUNT        5
#define TEXT_CAPACITY       160
#define ESP_COLOR           0xFF8C52FFu
#define RESERVED_COLOR      0xFF5E5873u
#define DATA_COLOR          0xFF56657Au
#define RECOVERY_COLOR      0xFF6B5F4Au
#define FREE_COLOR          0x29FFFFFFu

/* .partition-table columns as shares of the width: Partition, File system, Size, Used, Mount point, Label. */
static const float column_shares[COLUMN_COUNT] = { 0.29f, 0.155f, 0.125f, 0.125f, 0.165f, 0.14f };
static const char *const column_titles[COLUMN_COUNT] = { "Partition", "File system", "Size", "Used", "Mount point", "Label" };

const toolkit_option_t disk_mount_options[DISK_MOUNT_OPTION_COUNT] = {
    [SETUP_MOUNT_NONE] = { "Not set", "Not used by OcarinaOs" },
    [SETUP_MOUNT_ROOT] = { "/", "The system, apps and settings" },
    [SETUP_MOUNT_HOME] = { "/home", "Your files, kept apart from the system" },
    [SETUP_MOUNT_EFI]  = { "/boot/efi", "The EFI system partition the computer starts from" },
};

/* One table row: a partition of the plan or a free region between them. */
typedef struct {
    int            partition;             /* plan index, or -1 for free space */
    setup_region_t region;
} row_t;

static int rows_collect(const setup_partition_plan_t *plan, const setup_disk_t *disk, row_t *rows) {
    setup_region_t regions[SETUP_PARTITION_LIMIT + 1];
    int region_count = setup_plan_free_regions(plan, disk, regions, SETUP_PARTITION_LIMIT + 1), count = 0, next_region = 0;
    for (int index = 0; index <= plan->count; index++) {
        uint64_t start = index < plan->count ? plan->partitions[index].start : UINT64_MAX;
        while (next_region < region_count && regions[next_region].start < start) rows[count++] = (row_t){ -1, regions[next_region++] };
        if (index < plan->count && plan->partitions[index].action != SETUP_PARTITION_DELETE) rows[count++] = (row_t){ index, { 0, 0 } };
    }
    return count;
}

static int mountable(const setup_partition_t *partition) {
    return partition->filesystem == SETUP_FILESYSTEM_EXT4 || partition->filesystem == SETUP_FILESYSTEM_FAT32;
}

/* The mount dropdowns write after the frame: the choice they made reaches the plan at the start of the next one. */
static void mounts_apply(disk_page_t *page, setup_partition_plan_t *plan) {
    for (int index = 0; index < plan->count; index++)
        if (mountable(&plan->partitions[index])) plan->partitions[index].mount = (setup_mount_t)page->mounts[index];
}

static void mounts_mirror(disk_page_t *page, const setup_partition_plan_t *plan) {
    for (int index = 0; index < plan->count; index++) page->mounts[index] = (int)plan->partitions[index].mount;
}

/* ── Toolbar ────────────────────────────────────────────────────────────── */

/* Another disk's tab starts its plan again from what is on it. */
static void disk_switch(disk_page_t *page, setup_answers_t *answers, const setup_disk_t *disk) {
    snprintf(answers->disk, sizeof(answers->disk), "%s", disk->name);
    setup_plan_existing(answers, disk);
    mounts_mirror(page, &answers->partition_plan);
    page->selected = page->selected_free = -1;
}

static float tabs_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page, const toolkit_rectangle_t *area) {
    char labels[SETUP_DISK_LIMIT][TEXT_CAPACITY];
    toolkit_segment_t segments[SETUP_DISK_LIMIT];
    const setup_disk_t *disks[SETUP_DISK_LIMIT];
    int count = 0, chosen = 0;
    float width = 0;
    for (int index = 0; index < page->disk_count; index++) {
        const setup_disk_t *disk = &page->disks[index];
        if (disk->state != SETUP_DISK_USABLE) continue;
        char size[SETUP_SIZE_TEXT_CAPACITY];
        setup_disk_size_text(disk->bytes, size, sizeof(size));
        snprintf(labels[count], TEXT_CAPACITY, "%s · %s", disk->model, size);
        if (strcmp(disk->name, wizard->answers.disk) == 0) chosen = count;
        toolkit_text_t text = { labels[count], 0, 0, TAB_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
        float tab = 2 * TAB_PADDING_X + TAB_ICON_SIZE + TAB_ICON_GAP + toolkit_text_width(canvas, &text);
        if (tab > width) width = tab;
        segments[count] = (toolkit_segment_t){ labels[count], "ic_fluent_hard_drive_20_regular" };
        disks[count++] = disk;
    }
    width *= (float)count;
    if (width > area->width) width = area->width;
    int selected = chosen;
    if (toolkit_segmented(canvas, &(toolkit_segmented_t){ { area->x, area->y, width, TAB_HEIGHT }, segments, count, &selected, 1 }) && selected != chosen)
        disk_switch(page, &wizard->answers, disks[selected]);
    return width;
}

typedef struct {
    const char *label, *icon;
    int         disabled;
} action_t;

static float action_width(toolkit_canvas_t *canvas, const action_t *action) {
    toolkit_text_t text = { action->label, 0, 0, ACTION_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    return 2 * ACTION_PADDING_X + ACTION_ICON_SIZE + ACTION_ICON_GAP + toolkit_text_width(canvas, &text);
}

static void actions_describe(const disk_page_t *page, const setup_partition_plan_t *plan, action_t *actions) {
    const setup_partition_t *partition = page->selected >= 0 ? &plan->partitions[page->selected] : NULL;
    int created = partition && partition->action == SETUP_PARTITION_CREATE;
    int whole = partition && partition->kind == SETUP_PARTITION_EXTENDED;
    actions[0] = (action_t){ "New", "ic_fluent_add_20_regular", page->selected_free < 0 };
    actions[1] = (action_t){ "Delete", "ic_fluent_delete_20_regular", !partition };
    actions[2] = (action_t){ "Resize", "ic_fluent_resize_20_regular", !created };
    actions[3] = (action_t){ "Format", "ic_fluent_eraser_20_regular", !partition || whole };
    actions[4] = (action_t){ "New partition table", "ic_fluent_table_add_20_regular", 0 };
}

static void partition_delete(disk_page_t *page, setup_partition_plan_t *plan) {
    if (page->selected < 0) return;
    setup_partition_t *partition = &plan->partitions[page->selected];
    if (partition->action == SETUP_PARTITION_CREATE) {
        memmove(partition, partition + 1, (size_t)(plan->count - page->selected - 1) * sizeof(*partition));
        plan->count--;
    } else {
        partition->action = SETUP_PARTITION_DELETE;
        partition->mount = SETUP_MOUNT_NONE;
    }
    page->selected = -1;
}

static void action_run(setup_wizard_t *wizard, disk_page_t *page, int action) {
    static const disk_dialog_kind_t dialogs[ACTION_COUNT] = { DISK_DIALOG_NEW, DISK_DIALOG_NONE, DISK_DIALOG_RESIZE, DISK_DIALOG_FORMAT, DISK_DIALOG_TABLE };
    if (dialogs[action] != DISK_DIALOG_NONE) disk_dialog_open(page, &wizard->answers, dialogs[action]);
    else partition_delete(page, &wizard->answers.partition_plan);
}

static float actions_width_total(toolkit_canvas_t *canvas, const disk_page_t *page, const setup_partition_plan_t *plan) {
    action_t actions[ACTION_COUNT];
    actions_describe(page, plan, actions);
    float total = (ACTION_COUNT - 1) * ACTION_GAP;
    for (int index = 0; index < ACTION_COUNT; index++) total += action_width(canvas, &actions[index]);
    return total;
}

/* The action buttons right-aligned in the row, wrapping when the window is narrow; returns the y below them. */
static float actions_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page, const toolkit_rectangle_t *row) {
    action_t actions[ACTION_COUNT];
    actions_describe(page, &wizard->answers.partition_plan, actions);
    float total = actions_width_total(canvas, page, &wizard->answers.partition_plan), y = row->y;
    float x = total < row->width ? row->x + row->width - total : row->x;
    for (int index = 0; index < ACTION_COUNT; index++) {
        float width = action_width(canvas, &actions[index]);
        if (x + width > row->x + row->width && x > row->x) { x = row->x; y += ACTION_HEIGHT + ACTION_GAP; }
        toolkit_button_t button = { { x, y, width, ACTION_HEIGHT }, actions[index].label, actions[index].icon, TOOLKIT_BUTTON_STANDARD, ACTION_TEXT_SIZE,
                                    ACTION_RADIUS, actions[index].disabled, 1 };
        if (toolkit_button(canvas, &button)) action_run(wizard, page, index);
        x += width + ACTION_GAP;
    }
    return y + ACTION_HEIGHT;
}

/* ── Bar and table ──────────────────────────────────────────────────────── */

static void select_row(disk_page_t *page, const row_t *row, int free_index) {
    page->selected = row->partition;
    page->selected_free = row->partition < 0 ? free_index : -1;
}

/* A click on a bar segment chooses its row. */
static void bar_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page, const toolkit_rectangle_t *area) {
    const setup_partition_plan_t *plan = &wizard->answers.partition_plan;
    const setup_disk_t *disk = disk_page_chosen(&wizard->answers);
    setup_bar_segment_t placed[SETUP_BAR_SEGMENT_LIMIT];
    const setup_partition_t *selected = page->selected >= 0 ? &plan->partitions[page->selected] : NULL;
    int count = setup_partition_bar_draw(canvas, &(setup_partition_bar_t){ *area, disk, plan->partitions, plan->count, selected, 0 }, placed);
    setup_region_t regions[SETUP_PARTITION_LIMIT + 1];
    int region_count = setup_plan_free_regions(plan, disk, regions, SETUP_PARTITION_LIMIT + 1);
    for (int index = 0; index < count; index++) {
        if (!(toolkit_region(canvas, &(toolkit_region_t){ placed[index].area, 0, NULL, 0 }) & TOOLKIT_ACTIVATED)) continue;
        if (placed[index].partition) { page->selected = (int)(placed[index].partition - plan->partitions); page->selected_free = -1; continue; }
        for (int region = 0; region < region_count; region++)
            if (regions[region].start == placed[index].start) { page->selected = -1; page->selected_free = region; }
    }
}

static toolkit_color_t swatch_color(const setup_partition_t *partition) {
    if (!partition) return FREE_COLOR;
    if (partition->action == SETUP_PARTITION_CREATE && partition->mount == SETUP_MOUNT_ROOT) return TOOLKIT_COLOR_ACCENT;
    switch (partition->kind) {
    case SETUP_PARTITION_ESP:                return ESP_COLOR;
    case SETUP_PARTITION_MICROSOFT_RESERVED: return RESERVED_COLOR;
    case SETUP_PARTITION_RECOVERY:           return RECOVERY_COLOR;
    default:                                 return DATA_COLOR;
    }
}

typedef struct {
    char name[TEXT_CAPACITY], device[TEXT_CAPACITY], filesystem[TEXT_CAPACITY], size[TEXT_CAPACITY], used[TEXT_CAPACITY], label[TEXT_CAPACITY];
} row_texts_t;

static void row_describe(const setup_partition_t *partition, const row_t *row, row_texts_t *texts) {
    if (!partition) {
        snprintf(texts->name, TEXT_CAPACITY, "Free space");
        snprintf(texts->device, TEXT_CAPACITY, "Not partitioned");
        setup_partition_size_text(row->region.size, texts->size, TEXT_CAPACITY);
        snprintf(texts->filesystem, TEXT_CAPACITY, "–");
        snprintf(texts->used, TEXT_CAPACITY, "–");
        snprintf(texts->label, TEXT_CAPACITY, "–");
        return;
    }
    snprintf(texts->name, TEXT_CAPACITY, "%s", partition->name);
    snprintf(texts->device, TEXT_CAPACITY, "%s", partition->action == SETUP_PARTITION_CREATE ? "New" : partition->device);
    if (partition->action == SETUP_PARTITION_FORMAT) snprintf(texts->device + strlen(texts->device), TEXT_CAPACITY - strlen(texts->device), " · will be formatted");
    snprintf(texts->filesystem, TEXT_CAPACITY, "%s", partition->filesystem == SETUP_FILESYSTEM_NONE ? "None" : setup_filesystem_name(partition->filesystem));
    setup_partition_size_text(partition->size, texts->size, TEXT_CAPACITY);
    if (partition->action != SETUP_PARTITION_KEEP || !partition->used) snprintf(texts->used, TEXT_CAPACITY, "–");
    else setup_partition_size_text(partition->used, texts->used, TEXT_CAPACITY);
    snprintf(texts->label, TEXT_CAPACITY, "%s", partition->label[0] ? partition->label : "–");
}

/* A cell's text on one line, shortened with "…" when it does not fit its column. */
static void cell_text(toolkit_canvas_t *canvas, toolkit_text_t *text, float width) {
    char shortened[TEXT_CAPACITY];
    if (toolkit_text_width(canvas, text) > width) {
        size_t length = strlen(text->text);
        snprintf(shortened, sizeof(shortened), "%s", text->text);
        const char *original = text->text;
        text->text = shortened;
        while (length > 0 && toolkit_text_width(canvas, text) > width) {
            while (length > 0 && (shortened[length - 1] & 0xC0) == 0x80) length--;
            if (length > 0) length--;
            snprintf(shortened + length, sizeof(shortened) - length, "…");
        }
        toolkit_draw_text(canvas, text);
        text->text = original;
        return;
    }
    toolkit_draw_text(canvas, text);
}

typedef struct {
    float x[COLUMN_COUNT], width[COLUMN_COUNT];
} columns_t;

static columns_t columns_layout(const toolkit_rectangle_t *area) {
    columns_t columns;
    float x = area->x;
    for (int index = 0; index < COLUMN_COUNT; index++) {
        columns.x[index] = x;
        columns.width[index] = area->width * column_shares[index];
        x += columns.width[index];
    }
    return columns;
}

/* The mount point: a dropdown for a partition OcarinaOs can use, "–" for the others. */
static void mount_cell(toolkit_canvas_t *canvas, disk_page_t *page, int partition_index, const toolkit_rectangle_t *cell) {
    toolkit_rectangle_t dropdown = { cell->x + CELL_PADDING_X / 2, cell->y + (cell->height - MOUNT_HEIGHT) / 2, cell->width - CELL_PADDING_X, MOUNT_HEIGHT };
    toolkit_next(canvas, &(toolkit_next_t){ "Mount point", 0 });
    toolkit_dropdown(canvas, &(toolkit_dropdown_t){ dropdown, disk_mount_options, DISK_MOUNT_OPTION_COUNT, &page->mounts[partition_index] });
}

typedef struct {
    toolkit_rectangle_t area;
    const row_t        *row;
    int                 free_index;       /* the row's place among the free regions */
    const columns_t    *columns;
} row_view_t;

static void row_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page, const row_view_t *view) {
    const row_t *row = view->row;
    const setup_partition_t *partition = row->partition >= 0 ? &wizard->answers.partition_plan.partitions[row->partition] : NULL;
    int chosen = partition ? page->selected == row->partition : page->selected_free == view->free_index;
    row_texts_t texts;
    row_describe(partition, row, &texts);
    char name[TEXT_CAPACITY * 3 + 8];
    snprintf(name, sizeof(name), "%s, %s, %s", texts.name, texts.filesystem, texts.size);
    toolkit_next(canvas, &(toolkit_next_t){ name, 0 });
    if (toolkit_card(canvas, &(toolkit_card_t){ view->area, TOOLKIT_CARD_ROW, chosen, 0, ROW_RADIUS, 0 }) & TOOLKIT_ACTIVATED) select_row(page, row, view->free_index);
    const columns_t *columns = view->columns;
    float middle = view->area.y + view->area.height / 2, line = toolkit_text_line_height(canvas, CELL_TEXT_SIZE), x = columns->x[0] + CELL_PADDING_X;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, middle - SWATCH_SIZE / 2, SWATCH_SIZE, SWATCH_SIZE }, SWATCH_RADIUS, swatch_color(partition), NULL, 0, 0 });
    x += SWATCH_SIZE + SWATCH_GAP;
    float detail_line = toolkit_text_line_height(canvas, CELL_DETAIL_SIZE), name_width = columns->x[0] + columns->width[0] - CELL_PADDING_X - x;
    toolkit_text_t title = { texts.name, x, middle - (line + detail_line) / 2, CELL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_text_t device = { texts.device, x, title.y + line, CELL_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_TERTIARY, 0 };
    cell_text(canvas, &title, name_width);
    cell_text(canvas, &device, name_width);
    const char *cells[COLUMN_COUNT] = { NULL, texts.filesystem, texts.size, texts.used, NULL, texts.label };
    for (int column = 1; column < COLUMN_COUNT; column++) {
        toolkit_rectangle_t cell = { columns->x[column], view->area.y, columns->width[column], view->area.height };
        if (column == 4 && partition && mountable(partition)) { mount_cell(canvas, page, row->partition, &cell); continue; }
        toolkit_text_t text = { column == 4 ? "–" : cells[column], cell.x + CELL_PADDING_X, middle - line / 2, CELL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
        cell_text(canvas, &text, cell.width - 2 * CELL_PADDING_X);
    }
}

/* The column titles and a row per partition and free region; returns the y below the table. */
static float table_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page, const toolkit_rectangle_t *area) {
    columns_t columns = columns_layout(area);
    float y = area->y;
    for (int column = 0; column < COLUMN_COUNT; column++) {
        toolkit_text_t title = { column_titles[column], columns.x[column] + CELL_PADDING_X, y, HEADER_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
        cell_text(canvas, &title, columns.width[column] - 2 * CELL_PADDING_X);
    }
    y += toolkit_text_line_height(canvas, HEADER_SIZE) + HEADER_BOTTOM;
    row_t rows[ROW_LIMIT];
    int count = rows_collect(&wizard->answers.partition_plan, disk_page_chosen(&wizard->answers), rows), free_index = 0;
    for (int index = 0; index < count; index++) {
        row_draw(canvas, wizard, page, &(row_view_t){ { area->x, y, area->width, ROW_HEIGHT }, &rows[index], free_index, &columns });
        if (rows[index].partition < 0) free_index++;
        y += ROW_HEIGHT + ROW_GAP;
    }
    return y;
}

/* "Not ready to install yet" with the first rule the plan breaks. */
static float warning_draw(toolkit_canvas_t *canvas, const char *problem, const toolkit_rectangle_t *area) {
    float text_x = area->x + WARNING_PADDING_X + WARNING_ICON + WARNING_GAP, width = area->x + area->width - WARNING_PADDING_X - text_x;
    toolkit_text_t title = { "Not ready to install yet", text_x, 0, WARNING_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width };
    toolkit_text_t text = { problem, text_x, 0, WARNING_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width };
    float content = toolkit_text_height(canvas, &title) + toolkit_text_height(canvas, &text);
    toolkit_rectangle_t box = { area->x, area->y + WARNING_TOP, area->width, content + 2 * WARNING_PADDING_Y };
    toolkit_draw_box(canvas, &(toolkit_box_t){ box, WARNING_RADIUS, WARNING_FILL, NULL, WARNING_STROKE, 1 });
    float middle = box.y + box.height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_warning_24_color", { box.x + WARNING_PADDING_X, middle - WARNING_ICON / 2, WARNING_ICON, WARNING_ICON }, 0 });
    title.y = middle - content / 2;
    text.y = title.y + toolkit_draw_text(canvas, &title);
    toolkit_draw_text(canvas, &text);
    return WARNING_TOP + box.height;
}

void disk_manual_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page, const setup_layout_t *layout) {
    setup_partition_plan_t *plan = &wizard->answers.partition_plan;
    if (!disk_page_chosen(&wizard->answers)) return;
    mounts_apply(page, plan);
    const toolkit_rectangle_t *body = &layout->body;
    float y = setup_scroll_begin(canvas, &page->scroll, body);
    float tabs = tabs_draw(canvas, wizard, page, &(toolkit_rectangle_t){ body->x, y, body->width, TAB_HEIGHT });
    toolkit_rectangle_t row = { body->x + tabs + TOOLBAR_GAP, y, body->width - tabs - TOOLBAR_GAP, ACTION_HEIGHT };
    if (actions_width_total(canvas, page, plan) > row.width) row = (toolkit_rectangle_t){ body->x, y + TAB_HEIGHT + ACTION_GAP, body->width, ACTION_HEIGHT };
    y = actions_draw(canvas, wizard, page, &row) + TOOLBAR_BOTTOM;
    bar_draw(canvas, wizard, page, &(toolkit_rectangle_t){ body->x, y, body->width, BAR_HEIGHT });
    y = table_draw(canvas, wizard, page, &(toolkit_rectangle_t){ body->x, y + BAR_HEIGHT + TABLE_TOP, body->width, 0 });
    char problem[TEXT_CAPACITY];
    if (setup_plan_problem(plan, problem, sizeof(problem))) y += warning_draw(canvas, problem, &(toolkit_rectangle_t){ body->x, y, body->width, 0 });
    setup_scroll_end(canvas, &page->scroll, body, y);
    disk_dialog_draw(canvas, wizard, page);
    mounts_mirror(page, plan);
}

int disk_manual_key(setup_wizard_t *wizard, disk_page_t *page, const toolkit_key_t *key) {
    if (key->keysym == XKB_KEY_Delete && page->selected >= 0) { partition_delete(page, &wizard->answers.partition_plan); return 1; }
    if (key->keysym != XKB_KEY_Escape) return 0;
    page->view = DISK_VIEW_METHODS;
    page->view_changed = 1;
    return 1;
}
