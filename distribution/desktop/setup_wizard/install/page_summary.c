/* distribution/desktop/setup_wizard/install/page_summary.c — page 12: every answer with a Change link, the disk plan on top, then Install (docs/design/setup-summary-mockup.png). */
#include "setup_wizard.h"
#include "apps/apps.h"
#include "disk/disk.h"
#include <stdio.h>
#include <string.h>

#define TEXT_CAPACITY         192
#define LABEL_SIZE            12.8f
#define VALUE_SIZE            15.0f
#define VALUE_TOP             2.0f
#define ICON_SIZE             24.0f
#define ICON_GAP              16.0f
#define LINK_HEIGHT           44.0f
#define LINK_PADDING_X        14.0f
#define LINK_RADIUS           6.0f
#define LINK_TEXT_SIZE        15.0f
#define PLAN_PADDING_TOP      12.0f
#define PLAN_PADDING_RIGHT    8.0f
#define PLAN_PADDING_BOTTOM   14.0f
#define PLAN_PADDING_LEFT     18.0f
#define PLAN_RADIUS           10.0f
#define PLAN_STROKE           0x664CC2FFu   /* rgba(76, 194, 255, 0.4) */
#define PLAN_ANGLE            160.0f
#define ERASE_FILL            0x1AFF6373u   /* .erase-confirmation: rgba(255, 99, 115, 0.1) */
#define ERASE_STROKE          0xFFE5525Fu
#define ERASE_STROKE_WIDTH    2.0f
#define DANGER_TEXT           0xFFFF99A4u   /* --danger */
#define CHANGES_INDENT        40.0f
#define CHANGES_TOP           10.0f
#define CHANGES_RIGHT         10.0f
#define CHANGE_GAP            10.0f
#define CHANGE_PADDING_X      14.0f
#define CHANGE_PADDING_Y      10.0f
#define CHANGE_RADIUS         8.0f
#define CHANGE_FILL           0x33000000u   /* rgba(0, 0, 0, 0.2) */
#define CHANGE_ICON_SIZE      20.0f
#define CHANGE_ICON_GAP       12.0f
#define CHANGE_DETAIL_SIZE    14.0f
#define PLAN_NOTE_TOP         12.0f
#define PLAN_NOTE_SIZE        15.0f
#define PLAN_NOTE_ICON_GAP    10.0f
#define LIST_TOP              16.0f
#define LIST_ROWS             5
#define LIST_COLUMNS          2
#define ROW_GAP               8.0f
#define COLUMN_GAP            16.0f
#define ROW_HEIGHT            64.0f
#define ROW_PADDING_LEFT      18.0f
#define ROW_PADDING_RIGHT     8.0f
#define ROW_RADIUS            8.0f
#define ROW_STROKE            0x0DFFFFFFu
#define CHANGE_COLUMNS        3
#define MEGABYTE              1000000ull

static const toolkit_gradient_stop_t plan_stops[] = { { 0, 0x1F4CC2FFu }, { 1, 0x0A4CC2FFu } };   /* rgba(76,194,255,0.12) to 0.04 */

/* Answers that pages of later merges fill; until then the summary says so instead of guessing. */
static const char *const not_asked = "Not asked yet";

typedef struct {
    const char  *icon, *label;
    setup_step_t step;                 /* the page Change opens */
    void       (*value)(const setup_answers_t *answers, char *text);   /* writes at most TEXT_CAPACITY bytes */
} summary_row_t;

static void language_value(const setup_answers_t *answers, char *text) {
    const setup_language_t *language = &setup_languages[answers->language];
    if (strncmp(language->native_name, language->english_name, strlen(language->english_name)) == 0) snprintf(text, TEXT_CAPACITY, "%s", language->native_name);
    else snprintf(text, TEXT_CAPACITY, "%s (%s)", language->native_name, language->english_name);
}

static void text_size_value(const setup_answers_t *answers, char *text) {
    static const char *const sizes[] = {
        [SETUP_TEXT_SIZE_STANDARD] = "Standard (100%)", [SETUP_TEXT_SIZE_LARGE] = "Large (125%)", [SETUP_TEXT_SIZE_EXTRA_LARGE] = "Extra large (150%)",
    };
    snprintf(text, TEXT_CAPACITY, "%s", sizes[answers->text_size]);
}

static void keyboard_value(const setup_answers_t *answers, char *text) {
    snprintf(text, TEXT_CAPACITY, "Layout %s", answers->keyboard_layout);
}

/* "Budapest · Europe/Budapest": the city of the IANA name, then the name. */
static void time_zone_value(const setup_answers_t *answers, char *text) {
    const char *city = strrchr(answers->time_zone, '/');
    snprintf(text, TEXT_CAPACITY, "%s · %s", city ? city + 1 : answers->time_zone, answers->time_zone);
    for (char *character = text; *character && *character != ' '; character++)
        if (*character == '_') *character = ' ';
}

static void unanswered_value(const setup_answers_t *answers, char *text) {
    (void)answers;
    snprintf(text, TEXT_CAPACITY, "%s", not_asked);
}

static void edition_value(const setup_answers_t *answers, char *text) {
    snprintf(text, TEXT_CAPACITY, "%s", answers->edition == SETUP_EDITION_WORK ? "For work or organisation" : "For personal use (free)");
}

static void apps_value(const setup_answers_t *answers, char *text) {
    if (setup_apps_count(answers->apps) == 0) { snprintf(text, TEXT_CAPACITY, "None · add apps later in Store"); return; }
    char names[SETUP_NAMES_CAPACITY], size[SETUP_SIZE_TEXT_CAPACITY];
    setup_apps_names(answers->apps, names, sizeof(names));
    setup_size_format(setup_apps_download_megabytes(answers->apps) * MEGABYTE, size, sizeof(size));
    snprintf(text, TEXT_CAPACITY, "%s · %s download at the first start", names, size);
}

/* Column by column, as the mockup's grid-auto-flow: column. */
static const summary_row_t rows[LIST_ROWS * LIST_COLUMNS] = {
    { "ic_fluent_local_language_24_regular", "Language", SETUP_STEP_LANGUAGE, language_value },
    { "ic_fluent_text_font_size_24_regular", "Text size and voice", SETUP_STEP_TEXT_SIZE, text_size_value },
    { "ic_fluent_keyboard_24_regular", "Keyboard", SETUP_STEP_KEYBOARD, keyboard_value },
    { "ic_fluent_globe_location_24_regular", "Time zone", SETUP_STEP_TIME_ZONE, time_zone_value },
    { "ic_fluent_clock_24_regular", "Date and time", SETUP_STEP_DATE_TIME, unanswered_value },
    { "ic_fluent_plug_connected_24_regular", "Network", SETUP_STEP_NETWORK, unanswered_value },
    { "ic_fluent_home_20_regular", "Use", SETUP_STEP_EDITION, edition_value },
    { "ic_fluent_person_circle_24_regular", "Account", SETUP_STEP_ACCOUNT, unanswered_value },
    { "ic_fluent_shield_task_24_regular", "Privacy", SETUP_STEP_PRIVACY, unanswered_value },
    { "ic_fluent_apps_24_regular", "Apps", SETUP_STEP_APPS, apps_value },
};

/* "Change" at the right end of a row; it opens the step's page and exists only when the step has one. Returns its width. */
static float change_link(toolkit_canvas_t *canvas, setup_wizard_t *wizard, setup_step_t step, const toolkit_rectangle_t *row) {
    if (!setup_page(step)) return 0;
    toolkit_text_t label = { "Change", 0, 0, LINK_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_ACCENT, 0 };
    float width = toolkit_text_width(canvas, &label) + 2 * LINK_PADDING_X;
    toolkit_rectangle_t area = { row->x + row->width - width, row->y + (row->height - LINK_HEIGHT) / 2, width, LINK_HEIGHT };
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    if (state & TOOLKIT_ACTIVATED) wizard->requested_step = step;
    if (state & (TOOLKIT_HOVERED | TOOLKIT_PRESSED))
        toolkit_draw_box(canvas, &(toolkit_box_t){ area, LINK_RADIUS, (state & TOOLKIT_PRESSED) ? TOOLKIT_COLOR_CONTROL_PRESSED : TOOLKIT_COLOR_CONTROL_HOVER, NULL, 0, 0 });
    label.x = area.x + LINK_PADDING_X;
    label.y = area.y + (LINK_HEIGHT - toolkit_text_line_height(canvas, LINK_TEXT_SIZE)) / 2;
    toolkit_draw_text(canvas, &label);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &area, LINK_RADIUS);
    return width;
}

typedef struct {
    const char *label, *value;
    float       x, y, width;           /* top left of the label; the value is cut at width */
    float       value_size;
    toolkit_weight_t value_weight;
} labelled_t;

/* A small secondary label over a value line; returns the height of both. */
static float labelled_draw(toolkit_canvas_t *canvas, const labelled_t *text) {
    float label_line = toolkit_text_line_height(canvas, LABEL_SIZE), value_line = toolkit_text_line_height(canvas, text->value_size);
    toolkit_draw_text(canvas, &(toolkit_text_t){ text->label, text->x, text->y, LABEL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
    toolkit_canvas_clip(canvas, &(toolkit_rectangle_t){ text->x, text->y, text->width, label_line + VALUE_TOP + value_line });
    toolkit_draw_text(canvas, &(toolkit_text_t){ text->value, text->x, text->y + label_line + VALUE_TOP, text->value_size, text->value_weight, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    toolkit_canvas_clip(canvas, NULL);
    return label_line + VALUE_TOP + value_line;
}

static void row_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const summary_row_t *row, const toolkit_rectangle_t *area) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, ROW_RADIUS, TOOLKIT_COLOR_CARD, NULL, ROW_STROKE, 1 });
    float x = area->x + ROW_PADDING_LEFT, middle = area->y + area->height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ row->icon, { x, middle - ICON_SIZE / 2, ICON_SIZE, ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    x += ICON_SIZE + ICON_GAP;
    toolkit_rectangle_t inner = { area->x, area->y, area->width - ROW_PADDING_RIGHT, area->height };
    float link = change_link(canvas, wizard, row->step, &inner);
    char value[TEXT_CAPACITY];
    row->value(&wizard->answers, value);
    float height = toolkit_text_line_height(canvas, LABEL_SIZE) + VALUE_TOP + toolkit_text_line_height(canvas, VALUE_SIZE);
    labelled_draw(canvas, &(labelled_t){ row->label, value, x, middle - height / 2, inner.x + inner.width - link - ICON_GAP - x, VALUE_SIZE, TOOLKIT_WEIGHT_MEDIUM });
}

static void list_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, float x, float y, float width) {
    float column_width = (width - (LIST_COLUMNS - 1) * COLUMN_GAP) / LIST_COLUMNS;
    for (int index = 0; index < LIST_ROWS * LIST_COLUMNS; index++) {
        int column = index / LIST_ROWS, row = index % LIST_ROWS;
        row_draw(canvas, wizard, &rows[index], &(toolkit_rectangle_t){ x + column * (column_width + COLUMN_GAP), y + row * (ROW_HEIGHT + ROW_GAP), column_width, ROW_HEIGHT });
    }
}

typedef struct {
    const char *icon;
    char        title[TEXT_CAPACITY], detail[TEXT_CAPACITY];
} disk_change_t;

static int plan_destroys_data(const setup_partition_plan_t *plan) {
    for (int index = 0; index < plan->count; index++)
        if (plan->partitions[index].action == SETUP_PARTITION_DELETE || plan->partitions[index].action == SETUP_PARTITION_FORMAT) return 1;
    return plan->new_table;
}

static const char *mount_words(setup_mount_t mount) {
    static const char *const words[] = { [SETUP_MOUNT_NONE] = "", [SETUP_MOUNT_ROOT] = " ( / )", [SETUP_MOUNT_HOME] = " ( /home )", [SETUP_MOUNT_EFI] = "" };
    return words[mount];
}

/* One tile per thing Install does to the disk, in the plan's order; a new table is one "Erase" tile. */
static int changes_describe(const setup_disk_t *disk, const setup_partition_plan_t *plan, disk_change_t *changes) {
    int count = 0;
    char size[SETUP_SIZE_TEXT_CAPACITY], used[SETUP_SIZE_TEXT_CAPACITY];
    if (plan->new_table) {
        changes[count] = (disk_change_t){ "ic_fluent_delete_20_regular", "", "Every partition and file on it" };
        snprintf(changes[count++].title, TEXT_CAPACITY, "Erase %s", disk->model);
    }
    for (int index = 0; index < plan->count && count < SETUP_PARTITION_LIMIT; index++) {
        const setup_partition_t *partition = &plan->partitions[index];
        disk_change_t *change = &changes[count];
        setup_partition_size_text(partition->size, size, sizeof(size));
        setup_partition_size_text(partition->used, used, sizeof(used));
        switch (partition->action) {
        case SETUP_PARTITION_DELETE:
            if (plan->new_table) continue;
            *change = (disk_change_t){ "ic_fluent_delete_20_regular", "", "" };
            snprintf(change->title, TEXT_CAPACITY, "Delete %s", partition->name);
            snprintf(change->detail, TEXT_CAPACITY, partition->used ? "%s · %s of files lost" : "%s", size, used);
            break;
        case SETUP_PARTITION_FORMAT:
            *change = (disk_change_t){ "ic_fluent_eraser_20_regular", "", "" };
            snprintf(change->title, TEXT_CAPACITY, "Format %s%s", partition->name, mount_words(partition->mount));
            snprintf(change->detail, TEXT_CAPACITY, partition->used ? "As %s · %s of files lost" : "As %s", setup_filesystem_name(partition->filesystem), used);
            break;
        case SETUP_PARTITION_CREATE:
            *change = (disk_change_t){ "ic_fluent_add_20_regular", "", "" };
            snprintf(change->title, TEXT_CAPACITY, "Create %s%s", partition->name, mount_words(partition->mount));
            snprintf(change->detail, TEXT_CAPACITY, "New %s partition · %s", setup_filesystem_name(partition->filesystem), size);
            break;
        case SETUP_PARTITION_KEEP:
            if (partition->mount == SETUP_MOUNT_NONE) continue;
            *change = (disk_change_t){ "ic_fluent_checkmark_20_regular", "", "" };
            if (partition->mount == SETUP_MOUNT_EFI) {
                snprintf(change->title, TEXT_CAPACITY, "Reuse the EFI partition");
                snprintf(change->detail, TEXT_CAPACITY, "Not formatted · the boot menu offers every system");
            } else {
                snprintf(change->title, TEXT_CAPACITY, "Use %s%s", partition->name, mount_words(partition->mount));
                snprintf(change->detail, TEXT_CAPACITY, "Not formatted · files kept");
            }
            break;
        }
        count++;
    }
    return count;
}

static float change_text_width(float width) {
    return width - 2 * CHANGE_PADDING_X - CHANGE_ICON_SIZE - CHANGE_ICON_GAP;
}

static void change_lines(const disk_change_t *change, float width, toolkit_text_t *title, toolkit_text_t *detail) {
    *title = (toolkit_text_t){ change->title, 0, 0, VALUE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, change_text_width(width) };
    *detail = (toolkit_text_t){ change->detail, 0, 0, CHANGE_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, change_text_width(width) };
}

static float change_height(toolkit_canvas_t *canvas, const disk_change_t *change, float width) {
    toolkit_text_t title, detail;
    change_lines(change, width, &title, &detail);
    return 2 * CHANGE_PADDING_Y + toolkit_text_height(canvas, &title) + toolkit_text_height(canvas, &detail);
}

static void change_draw(toolkit_canvas_t *canvas, const disk_change_t *change, const toolkit_rectangle_t *area) {
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CHANGE_RADIUS, CHANGE_FILL, NULL, 0, 0 });
    float x = area->x + CHANGE_PADDING_X, middle = area->y + area->height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ change->icon, { x, middle - CHANGE_ICON_SIZE / 2, CHANGE_ICON_SIZE, CHANGE_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    toolkit_text_t title, detail;
    change_lines(change, area->width, &title, &detail);
    title.x = detail.x = x + CHANGE_ICON_SIZE + CHANGE_ICON_GAP;
    title.y = middle - (toolkit_text_height(canvas, &title) + toolkit_text_height(canvas, &detail)) / 2;
    detail.y = title.y + toolkit_draw_text(canvas, &title);
    toolkit_draw_text(canvas, &detail);
}

/* The tiles three to a row, each row as tall as its tallest tile; returns their height (draw 0 only measures). */
static float changes_flow(toolkit_canvas_t *canvas, const setup_answers_t *answers, const toolkit_rectangle_t *area, int draw) {
    const setup_disk_t *disk = setup_disk_find(answers->disk);
    if (!disk) return 0;
    disk_change_t changes[SETUP_PARTITION_LIMIT];
    int count = changes_describe(disk, &answers->partition_plan, changes);
    float width = (area->width - (CHANGE_COLUMNS - 1) * CHANGE_GAP) / CHANGE_COLUMNS, y = area->y;
    for (int first = 0; first < count; first += CHANGE_COLUMNS) {
        float row = 0;
        for (int index = first; index < count && index < first + CHANGE_COLUMNS; index++) {
            float height = change_height(canvas, &changes[index], width);
            if (height > row) row = height;
        }
        for (int index = first; draw && index < count && index < first + CHANGE_COLUMNS; index++)
            change_draw(canvas, &changes[index], &(toolkit_rectangle_t){ area->x + (index - first) * (width + CHANGE_GAP), y, width, row });
        y += row + CHANGE_GAP;
    }
    return count ? y - CHANGE_GAP - area->y : 0;
}

static void plan_title(const setup_answers_t *answers, char *text) {
    const setup_disk_t *disk = setup_disk_find(answers->disk);
    char size[SETUP_SIZE_TEXT_CAPACITY];
    if (!disk) { snprintf(text, TEXT_CAPACITY, "No disk chosen"); return; }
    setup_disk_size_text(disk->bytes, size, sizeof(size));
    if (answers->disk_method == SETUP_DISK_METHOD_ERASE) snprintf(text, TEXT_CAPACITY, "%s (%s), the whole disk", disk->model, size);
    else if (answers->disk_method == SETUP_DISK_METHOD_MANUAL) snprintf(text, TEXT_CAPACITY, "%s (%s), your own partitions", disk->model, size);
    else snprintf(text, TEXT_CAPACITY, "%s (%s), beside %s", disk->model, size, disk->system[0] ? disk->system : "your files");
}

static void plan_note_text(const setup_answers_t *answers, char *text, const char **icon) {
    const setup_disk_t *disk = setup_disk_find(answers->disk);
    *icon = "ic_fluent_warning_24_color";
    if (!disk) { *icon = "ic_fluent_info_20_regular"; snprintf(text, TEXT_CAPACITY, "Go back to the Disk page and choose where OcarinaOs goes."); }
    else if (answers->partition_plan.new_table) snprintf(text, TEXT_CAPACITY, "Everything on %s is erased. Your other disks are not changed.", disk->model);
    else if (plan_destroys_data(&answers->partition_plan)) snprintf(text, TEXT_CAPACITY, "The partitions above that are deleted or formatted lose their files. Your other disks are not changed.");
    else { *icon = "ic_fluent_shield_checkmark_24_regular"; snprintf(text, TEXT_CAPACITY, "Nothing is erased. Your other disks are not changed."); }
}

static toolkit_text_t plan_note(const setup_answers_t *answers, char *text, float x, float width) {
    const char *icon;
    plan_note_text(answers, text, &icon);
    int danger = plan_destroys_data(&answers->partition_plan);
    return (toolkit_text_t){ text, x + CHANGE_ICON_SIZE + PLAN_NOTE_ICON_GAP, 0, PLAN_NOTE_SIZE, TOOLKIT_WEIGHT_REGULAR, danger ? DANGER_TEXT : TOOLKIT_COLOR_TEXT_SECONDARY,
                             width - CHANGE_ICON_SIZE - PLAN_NOTE_ICON_GAP };
}

static void plan_background(const setup_answers_t *answers, toolkit_canvas_t *canvas, const toolkit_rectangle_t *card) {
    if (plan_destroys_data(&answers->partition_plan)) { toolkit_draw_box(canvas, &(toolkit_box_t){ *card, PLAN_RADIUS, ERASE_FILL, NULL, ERASE_STROKE, ERASE_STROKE_WIDTH }); return; }
    toolkit_gradient_t fill = { .area = *card, .stops = plan_stops, .stop_count = sizeof(plan_stops) / sizeof(plan_stops[0]) };
    toolkit_gradient_set_angle(&fill, PLAN_ANGLE);
    toolkit_draw_box(canvas, &(toolkit_box_t){ *card, PLAN_RADIUS, 0, &fill, PLAN_STROKE, 1 });
}

/* The disk card: what Install does to which disk; red when it erases. Returns its height. */
static float plan_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *body) {
    const setup_answers_t *answers = &wizard->answers;
    float x = body->x + PLAN_PADDING_LEFT, inner_x = x + CHANGES_INDENT, inner_width = body->x + body->width - PLAN_PADDING_RIGHT - CHANGES_RIGHT - inner_x;
    char note_text[TEXT_CAPACITY];
    toolkit_text_t note = plan_note(answers, note_text, inner_x, inner_width);
    float changes = changes_flow(canvas, answers, &(toolkit_rectangle_t){ inner_x, 0, inner_width, 0 }, 0);
    float height = PLAN_PADDING_TOP + LINK_HEIGHT + (changes > 0 ? CHANGES_TOP + changes : 0) + PLAN_NOTE_TOP + toolkit_text_height(canvas, &note) + PLAN_PADDING_BOTTOM;
    toolkit_rectangle_t card = { body->x, body->y, body->width, height };
    plan_background(answers, canvas, &card);
    float y = card.y + PLAN_PADDING_TOP;
    toolkit_rectangle_t header = { card.x, y, card.width - PLAN_PADDING_RIGHT, LINK_HEIGHT };
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_hard_drive_24_regular", { x, y + (LINK_HEIGHT - ICON_SIZE) / 2, ICON_SIZE, ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    float link = change_link(canvas, wizard, SETUP_STEP_DISK, &header);
    char title[TEXT_CAPACITY];
    plan_title(answers, title);
    float text_x = x + ICON_SIZE + ICON_GAP, label_height = toolkit_text_line_height(canvas, LABEL_SIZE) + VALUE_TOP + toolkit_text_line_height(canvas, VALUE_SIZE);
    labelled_draw(canvas, &(labelled_t){ "Disk", title, text_x, y + (LINK_HEIGHT - label_height) / 2, header.x + header.width - link - text_x, VALUE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD });
    y += LINK_HEIGHT;
    if (changes > 0) y += CHANGES_TOP + changes_flow(canvas, answers, &(toolkit_rectangle_t){ inner_x, y + CHANGES_TOP, inner_width, 0 }, 1);
    note.y = y + PLAN_NOTE_TOP;
    float line = toolkit_text_line_height(canvas, PLAN_NOTE_SIZE);
    const char *icon;
    plan_note_text(answers, note_text, &icon);
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { inner_x, note.y + (line - CHANGE_ICON_SIZE) / 2, CHANGE_ICON_SIZE, CHANGE_ICON_SIZE }, TOOLKIT_COLOR_TEXT_SECONDARY });
    toolkit_draw_text(canvas, &note);
    return card.height;
}

static void summary_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    float plan = plan_draw(canvas, wizard, body);
    list_draw(canvas, wizard, body->x, body->y + plan + LIST_TOP, body->width);
    setup_footer_note(canvas, layout, "ic_fluent_power_24_regular", "Installing takes a few minutes. Keep the computer plugged in.");
}

static int summary_can_continue(const setup_wizard_t *wizard) {
    return setup_disk_find(wizard->answers.disk) != NULL && wizard->answers.partition_plan.count > 0;
}

const setup_page_t setup_page_summary = {
    .title = "Check your choices",
    .lead = "Nothing on this computer has changed yet. Press Install when everything looks right.",
    .footer = SETUP_FOOTER_INSTALL,
    .draw = summary_draw, .can_continue = summary_can_continue,
};
