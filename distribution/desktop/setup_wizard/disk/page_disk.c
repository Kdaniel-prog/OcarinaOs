/* distribution/desktop/setup_wizard/disk/page_disk.c — page 8: the disk and how OcarinaOs uses it (docs/design/setup-disk-mockup.png, setup-disk-erase-mockup.png). */
#include "disk_page.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define SECTION_SIZE        15.0f
#define SECTION_DETAIL_SIZE 14.0f
#define SECTION_GAP         10.0f
#define CARD_GAP            12.0f
#define CARD_COLUMNS        3
#define LOOK_AGAIN_WIDTH    132.0f
#define LOOK_AGAIN_HEIGHT   40.0f
#define CARD_RADIUS         10.0f
#define CARD_PADDING_X      18.0f
#define CARD_PADDING_Y      12.0f
#define CARD_TITLE_SIZE     16.0f
#define CARD_TEXT_SIZE      14.0f
#define DISK_CARD_MINIMUM   88.0f
#define DISK_ICON_SIZE      32.0f
#define DISK_ICON_GAP       16.0f
#define RADIO_SIZE          24.0f
#define RADIO_GAP           14.0f
#define REASSURANCE_TOP     10.0f
#define REASSURANCE_BOTTOM  18.0f
#define REASSURANCE_SIZE    15.0f
#define REASSURANCE_ICON    20.0f
#define REASSURANCE_GAP     10.0f
#define METHOD_MINIMUM      76.0f
#define METHOD_ICON_SIZE    26.0f
#define METHOD_GAP          14.0f
#define METHOD_FIRST_SHARE  1.1f            /* grid-template-columns: 1.1fr 1fr 1fr */
#define PILL_GAP            10.0f
#define SMALL_TOP           3.0f
#define CHEVRON_SIZE        16.0f
#define DETAIL_TOP          12.0f
#define DETAIL_PADDING_X    20.0f
#define DETAIL_PADDING_Y    18.0f
#define BAR_LABEL_WIDTH     64.0f
#define BAR_LABEL_GAP       14.0f
#define BAR_HEIGHT          52.0f
#define BAR_GAP             10.0f
#define BAR_LABEL_SIZE      14.0f
#define HANDLE_WIDTH        20.0f
#define HANDLE_HEIGHT       48.0f
#define HANDLE_HIT          44.0f
#define HANDLE_STROKE       4.0f
#define HANDLE_HALO         3.0f
#define HANDLE_FILL         0xFFF2F2F2u
#define HANDLE_HALO_COLOR   0x404CC2FFu   /* rgba(76, 194, 255, 0.25) */
#define HANDLE_STEP         (5 * SETUP_GIBIBYTE_MEBIBYTES)
#define SPLIT_TOP           16.0f
#define SPLIT_GAP           28.0f
#define SPLIT_LABEL_GAP     10.0f
#define SPLIT_LABEL_SIZE    15.0f
#define FIELD_WIDTH         88.0f
#define FIELD_HEIGHT        44.0f
#define SPLIT_HINT_WIDTH    360.0f
#define SPLIT_HINT_SIZE     14.0f
#define NOTES_TOP           16.0f
#define NOTES_PADDING_TOP   14.0f
#define NOTES_GAP           32.0f
#define NOTES_SIZE          15.0f
#define NOTES_ICON          20.0f
#define NOTES_ICON_GAP      10.0f
#define NOTES_ROW_GAP       8.0f
#define ERASE_TOP           18.0f
#define ERASE_PADDING_X     20.0f
#define ERASE_PADDING_Y     16.0f
#define ERASE_RADIUS        10.0f
#define ERASE_FILL          0x1AFF6373u   /* rgba(255, 99, 115, 0.1) */
#define ERASE_STROKE        0xFFE5525Fu
#define ERASE_ICON          30.0f
#define ERASE_GAP           16.0f
#define CONFIRM_PADDING_X   14.0f
#define CONFIRM_PADDING_Y   10.0f
#define CONFIRM_RADIUS      8.0f
#define CONFIRM_FILL        0x33000000u
#define CONFIRM_BOX         20.0f
#define CONFIRM_GAP         12.0f
#define CONFIRM_TEXT_SIZE   15.0f
#define DISK_GROUP          1
#define METHOD_GROUP        2
#define TEXT_CAPACITY       192
#define LINE_LIMIT          4

static disk_page_t page_state = { .selected = -1, .selected_free = -1 };

const setup_disk_t *setup_disk_find(const char *name) {
    for (int index = 0; index < page_state.disk_count; index++)
        if (strcmp(page_state.disks[index].name, name) == 0) return &page_state.disks[index];
    return NULL;
}

const setup_disk_t *disk_page_chosen(const setup_answers_t *answers) {
    return answers->disk[0] ? setup_disk_find(answers->disk) : NULL;
}

static int disk_usable(const setup_disk_t *disk) {
    return disk->state == SETUP_DISK_USABLE;
}

static int disk_has_data(const setup_disk_t *disk) {
    return disk->partition_count > 0 || disk->whole_filesystem != SETUP_FILESYSTEM_NONE;
}

static uint64_t free_space_room(const setup_disk_t *disk) {
    uint64_t region = setup_disk_largest_free(disk).size, overhead = setup_disk_free_space_overhead(disk);
    return region > overhead ? region - overhead : 0;
}

static int free_space_fits(const setup_disk_t *disk) {
    return free_space_room(disk) >= SETUP_ROOT_MINIMUM;
}

/* ── Plans and the split fields ─────────────────────────────────────────── */

static void number_text(uint64_t mebibytes, char *text) {
    snprintf(text, DISK_NUMBER_CAPACITY, "%llu", (unsigned long long)(mebibytes / SETUP_GIBIBYTE_MEBIBYTES));
}

static void split_fields_update(disk_page_t *page, const setup_answers_t *answers, const setup_disk_t *disk) {
    uint64_t room = free_space_room(disk);
    number_text(answers->ocarina_size, page->ocarina_size);
    number_text(room > answers->ocarina_size ? room - answers->ocarina_size : 0, page->free_size);
}

static void plan_build(disk_page_t *page, setup_answers_t *answers, const setup_disk_t *disk) {
    if (answers->disk_method == SETUP_DISK_METHOD_FREE_SPACE) setup_plan_free_space(answers, disk);
    else if (answers->disk_method == SETUP_DISK_METHOD_ERASE) setup_plan_erase(answers, disk);
    else setup_plan_existing(answers, disk);
    split_fields_update(page, answers, disk);
}

static void method_choose(disk_page_t *page, setup_answers_t *answers, setup_disk_method_t method) {
    const setup_disk_t *disk = disk_page_chosen(answers);
    if (!disk || (answers->disk_method == method && answers->partition_plan.count)) return;
    answers->disk_method = method;
    answers->erase_confirmed = 0;
    plan_build(page, answers, disk);
}

static void disk_choose(disk_page_t *page, setup_answers_t *answers, const setup_disk_t *disk) {
    snprintf(answers->disk, sizeof(answers->disk), "%s", disk->name);
    answers->erase_confirmed = 0;
    answers->ocarina_size = 0;
    answers->disk_method = free_space_fits(disk) ? SETUP_DISK_METHOD_FREE_SPACE : SETUP_DISK_METHOD_ERASE;
    plan_build(page, answers, disk);
}

static void ocarina_size_set(setup_answers_t *answers, uint64_t mebibytes) {
    const setup_disk_t *disk = disk_page_chosen(answers);
    uint64_t room = free_space_room(disk);
    if (mebibytes > room) mebibytes = room;
    if (mebibytes < SETUP_ROOT_MINIMUM) mebibytes = SETUP_ROOT_MINIMUM;
    answers->ocarina_size = mebibytes;
    setup_plan_free_space(answers, disk);
}

/* A rescan keeps the plan of a disk that is still there; otherwise the first usable disk is chosen. */
static void disk_enter(setup_wizard_t *wizard) {
    disk_page_t *page = &page_state;
    setup_answers_t *answers = &wizard->answers;
    page->disk_count = setup_disks_scan(page->disks, SETUP_DISK_LIMIT);
    page->view = DISK_VIEW_METHODS;
    page->dialog.kind = DISK_DIALOG_NONE;
    page->scroll.offset = 0;
    const setup_disk_t *disk = disk_page_chosen(answers);
    if (disk && disk_usable(disk) && answers->partition_plan.count) { split_fields_update(page, answers, disk); return; }
    answers->disk[0] = '\0';
    answers->partition_plan = (setup_partition_plan_t){ 0 };
    for (int index = 0; index < page->disk_count; index++)
        if (disk_usable(&page->disks[index])) { disk_choose(page, answers, &page->disks[index]); return; }
}

/* ── Text blocks ────────────────────────────────────────────────────────── */

static float lines_height(toolkit_canvas_t *canvas, const toolkit_text_t *lines, int count) {
    float height = 0;
    for (int index = 0; index < count; index++) height += toolkit_text_height(canvas, &lines[index]);
    return height;
}

static float lines_draw(toolkit_canvas_t *canvas, toolkit_text_t *lines, int count, float top) {
    float y = top;
    for (int index = 0; index < count; index++) {
        lines[index].y = y;
        y += toolkit_draw_text(canvas, &lines[index]);
    }
    return y - top;
}

/* ── Disk cards ─────────────────────────────────────────────────────────── */

typedef struct {
    char size[TEXT_CAPACITY], contents[TEXT_CAPACITY];
} disk_texts_t;

static int disk_lines(const setup_disk_t *disk, disk_texts_t *texts, toolkit_text_t *lines, float width) {
    char size[SETUP_SIZE_TEXT_CAPACITY];
    setup_disk_size_text(disk->bytes, size, sizeof(size));
    snprintf(texts->size, sizeof(texts->size), "%s · %s", size, setup_bus_name(disk->bus));
    setup_disk_contents(disk, texts->contents, sizeof(texts->contents));
    int usable = disk_usable(disk);
    lines[0] = (toolkit_text_t){ disk->model, 0, 0, CARD_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, usable ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_TERTIARY, width };
    lines[1] = (toolkit_text_t){ texts->size, 0, 0, CARD_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, usable ? TOOLKIT_COLOR_TEXT_SECONDARY : TOOLKIT_COLOR_TEXT_TERTIARY, width };
    lines[2] = (toolkit_text_t){ texts->contents, 0, 0, CARD_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, usable ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_TERTIARY, width };
    return 3;
}

static float disk_text_width(float card_width) {
    return card_width - 2 * CARD_PADDING_X - DISK_ICON_SIZE - DISK_ICON_GAP - RADIO_GAP - RADIO_SIZE;
}

static float disk_card_height(toolkit_canvas_t *canvas, const setup_disk_t *disk, float width) {
    disk_texts_t texts;
    toolkit_text_t lines[LINE_LIMIT];
    float height = lines_height(canvas, lines, disk_lines(disk, &texts, lines, disk_text_width(width))) + 2 * CARD_PADDING_Y;
    return height > DISK_CARD_MINIMUM ? height : DISK_CARD_MINIMUM;
}

static void disk_card(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_disk_t *disk, const toolkit_rectangle_t *card) {
    int chosen = strcmp(wizard->answers.disk, disk->name) == 0, usable = disk_usable(disk);
    char name[TEXT_CAPACITY];
    snprintf(name, sizeof(name), "%s disk", disk->model);
    toolkit_next(canvas, &(toolkit_next_t){ .name = name });
    uint32_t state = toolkit_card(canvas, &(toolkit_card_t){ *card, TOOLKIT_CARD_CHOICE, chosen, DISK_GROUP, CARD_RADIUS, usable ? 0 : TOOLKIT_CARD_DISABLED });
    if ((state & TOOLKIT_ACTIVATED) && !chosen) disk_choose(&page_state, &wizard->answers, disk);
    float middle = card->y + card->height / 2, x = card->x + CARD_PADDING_X;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ disk->bus == SETUP_BUS_USB ? "ic_fluent_usb_stick_24_regular" : "ic_fluent_hard_drive_24_regular",
                                                 { x, middle - DISK_ICON_SIZE / 2, DISK_ICON_SIZE, DISK_ICON_SIZE },
                                                 usable ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_TERTIARY });
    disk_texts_t texts;
    toolkit_text_t lines[LINE_LIMIT];
    int count = disk_lines(disk, &texts, lines, disk_text_width(card->width));
    for (int index = 0; index < count; index++) lines[index].x = x + DISK_ICON_SIZE + DISK_ICON_GAP;
    lines_draw(canvas, lines, count, middle - lines_height(canvas, lines, count) / 2);
    if (usable)
        toolkit_draw_radio(canvas, &(toolkit_mark_t){ { card->x + card->width - CARD_PADDING_X - RADIO_SIZE, middle - RADIO_SIZE / 2, RADIO_SIZE, RADIO_SIZE }, chosen, 0 });
}

/* The card shown when no disk was found, with "Look again" (a disk plugged in later); returns its height. */
static float no_disk_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const toolkit_rectangle_t *area) {
    setup_card_t card = { "ic_fluent_hard_drive_24_regular", "No disk found",
                          "Connect a disk of at least 41 GB, then press Look again.", SETUP_CARD_SETTING, LOOK_AGAIN_WIDTH, 0 };
    setup_card_fit(canvas, &card, area->width, LOOK_AGAIN_HEIGHT);
    float height = setup_card_height(canvas, &card, area->width);
    toolkit_rectangle_t control = setup_card_draw(canvas, &card, &(toolkit_rectangle_t){ area->x, area->y, area->width, height }, SETUP_CARD_ALONE);
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Look again", .first_focus = 1 });
    if (toolkit_button(canvas, &(toolkit_button_t){ { control.x, control.y + (control.height - LOOK_AGAIN_HEIGHT) / 2, LOOK_AGAIN_WIDTH, LOOK_AGAIN_HEIGHT },
                                                    "Look again", "ic_fluent_arrow_sync_20_regular", TOOLKIT_BUTTON_STANDARD, 0, 0, 0, 1 }))
        disk_enter(wizard);
    return height;
}

/* "Disk  3 found", the cards three to a row, and "Your other disks will not be changed."; returns the y below them. */
static float disks_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, float x, float y, float width) {
    char found[TEXT_CAPACITY];
    snprintf(found, sizeof(found), "%d found", page_state.disk_count);
    toolkit_text_t section = { "Disk", x, y, SECTION_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float line = toolkit_text_line_height(canvas, SECTION_SIZE);
    toolkit_draw_text(canvas, &section);
    toolkit_text_t count = { found, x + toolkit_text_width(canvas, &section) + SECTION_GAP, y + line - toolkit_text_line_height(canvas, SECTION_DETAIL_SIZE),
                             SECTION_DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    toolkit_draw_text(canvas, &count);
    y += line + SECTION_GAP;
    if (!page_state.disk_count) return y + no_disk_draw(canvas, wizard, &(toolkit_rectangle_t){ x, y, width, 0 }) + REASSURANCE_BOTTOM;
    float card_width = (width - (CARD_COLUMNS - 1) * CARD_GAP) / CARD_COLUMNS;
    for (int first = 0; first < page_state.disk_count; first += CARD_COLUMNS) {
        float row = 0;
        for (int index = first; index < first + CARD_COLUMNS && index < page_state.disk_count; index++) {
            float height = disk_card_height(canvas, &page_state.disks[index], card_width);
            if (height > row) row = height;
        }
        for (int index = first; index < first + CARD_COLUMNS && index < page_state.disk_count; index++)
            disk_card(canvas, wizard, &page_state.disks[index], &(toolkit_rectangle_t){ x + (index - first) * (card_width + CARD_GAP), y, card_width, row });
        y += row + CARD_GAP;
    }
    y += REASSURANCE_TOP - CARD_GAP;
    if (page_state.disk_count > 1) {
        toolkit_text_t text = { "Your other disks will not be changed.", x + REASSURANCE_ICON + REASSURANCE_GAP, y, REASSURANCE_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                TOOLKIT_COLOR_TEXT_PRIMARY, width - REASSURANCE_ICON - REASSURANCE_GAP };
        float text_line = toolkit_text_line_height(canvas, REASSURANCE_SIZE);
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_shield_checkmark_24_regular", { x, y + (text_line - REASSURANCE_ICON) / 2, REASSURANCE_ICON, REASSURANCE_ICON },
                                                     TOOLKIT_COLOR_TEXT_SECONDARY });
        y += toolkit_draw_text(canvas, &text);
    }
    return y + REASSURANCE_BOTTOM;
}

/* ── Method cards ───────────────────────────────────────────────────────── */

typedef struct {
    const char   *icon, *title, *pill, *text, *name;
    int           chosen, disabled, advanced;   /* advanced: dashed, no radio, a chevron: it opens the editor */
} method_card_t;

static float method_text_x(const method_card_t *method) {
    return CARD_PADDING_X + (method->advanced ? 0 : RADIO_SIZE + METHOD_GAP) + METHOD_ICON_SIZE + METHOD_GAP;
}

static float method_text_width(const method_card_t *method, float width) {
    return width - method_text_x(method) - CARD_PADDING_X - (method->advanced ? CHEVRON_SIZE + METHOD_GAP : 0);
}

static setup_pill_t method_pill(const method_card_t *method) {
    return (setup_pill_t){ method->pill, 0, 0, method->advanced ? SETUP_PILL_QUIET : SETUP_PILL_ACCENT };
}

/* The pill sits beside the title, or under it when both do not fit. */
static int method_pill_wraps(toolkit_canvas_t *canvas, const method_card_t *method, const toolkit_text_t *title) {
    setup_pill_t pill = method_pill(method);
    return method->pill && toolkit_text_width(canvas, title) + PILL_GAP + setup_pill_width(canvas, &pill) > title->maximum_width;
}

static void method_lines(const method_card_t *method, float width, toolkit_text_t *title, toolkit_text_t *text) {
    toolkit_color_t primary = method->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_PRIMARY;
    *title = (toolkit_text_t){ method->title, 0, 0, CARD_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, primary, width };
    *text = (toolkit_text_t){ method->text, 0, 0, CARD_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, method->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_SECONDARY, width };
}

static float method_content_height(toolkit_canvas_t *canvas, const method_card_t *method, float width) {
    toolkit_text_t title, text;
    method_lines(method, method_text_width(method, width), &title, &text);
    float height = toolkit_text_height(canvas, &title) + SMALL_TOP + toolkit_text_height(canvas, &text);
    return height + (method_pill_wraps(canvas, method, &title) ? PILL_GAP + setup_pill_height(canvas) : 0);
}

static uint32_t method_card_draw(toolkit_canvas_t *canvas, const method_card_t *method, const toolkit_rectangle_t *card) {
    uint32_t flags = (method->advanced ? TOOLKIT_CARD_QUIET : 0) | (method->disabled ? TOOLKIT_CARD_DISABLED : 0);
    toolkit_next(canvas, &(toolkit_next_t){ .name = method->name });
    uint32_t state = toolkit_card(canvas, &(toolkit_card_t){ *card, TOOLKIT_CARD_CHOICE, method->chosen, method->advanced ? 0 : METHOD_GROUP, CARD_RADIUS, flags });
    float middle = card->y + card->height / 2, x = card->x + CARD_PADDING_X;
    toolkit_color_t color = method->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_PRIMARY;
    if (!method->advanced) {
        toolkit_draw_radio(canvas, &(toolkit_mark_t){ { x, middle - RADIO_SIZE / 2, RADIO_SIZE, RADIO_SIZE }, method->chosen, method->disabled });
        x += RADIO_SIZE + METHOD_GAP;
    }
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ method->icon, { x, middle - METHOD_ICON_SIZE / 2, METHOD_ICON_SIZE, METHOD_ICON_SIZE }, color });
    toolkit_text_t title, text;
    method_lines(method, method_text_width(method, card->width), &title, &text);
    title.x = text.x = card->x + method_text_x(method);
    title.y = middle - method_content_height(canvas, method, card->width) / 2;
    float title_height = toolkit_draw_text(canvas, &title), line = toolkit_text_line_height(canvas, CARD_TITLE_SIZE);
    text.y = title.y + title_height + SMALL_TOP;
    if (method->pill) {
        setup_pill_t pill = method_pill(method);
        pill.x = title.x + toolkit_text_width(canvas, &title) + PILL_GAP;
        pill.y = title.y + (line - setup_pill_height(canvas)) / 2;
        if (method_pill_wraps(canvas, method, &title)) {
            pill.x = title.x;
            pill.y = title.y + title_height + PILL_GAP;
            text.y += PILL_GAP + setup_pill_height(canvas);
        }
        setup_pill_draw(canvas, &pill);
    }
    toolkit_draw_text(canvas, &text);
    if (method->advanced)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_chevron_right_16_regular",
                                                     { card->x + card->width - CARD_PADDING_X - CHEVRON_SIZE, middle - CHEVRON_SIZE / 2, CHEVRON_SIZE, CHEVRON_SIZE },
                                                     TOOLKIT_COLOR_TEXT_SECONDARY });
    return state;
}

typedef struct {
    char beside[TEXT_CAPACITY], keeps[TEXT_CAPACITY], free_name[2 * TEXT_CAPACITY + 4], erase_name[TEXT_CAPACITY];
} method_texts_t;

static void methods_describe(const setup_disk_t *disk, const setup_answers_t *answers, method_card_t *methods, method_texts_t *texts) {
    int fits = free_space_fits(disk), data = disk_has_data(disk);
    if (disk->system[0]) {
        snprintf(texts->beside, sizeof(texts->beside), "Install beside %s", disk->system);
        snprintf(texts->keeps, sizeof(texts->keeps), "Keeps %s and all your files", disk->system);
    } else {
        snprintf(texts->beside, sizeof(texts->beside), data ? "Install beside your files" : "Use the free space");
        snprintf(texts->keeps, sizeof(texts->keeps), data ? "Keeps all your files" : "Leaves the rest of the disk free");
    }
    if (!fits) snprintf(texts->keeps, sizeof(texts->keeps), disk->table == SETUP_TABLE_GPT ? "Not enough free space on this disk" : "Needs a disk with a GPT partition table");
    snprintf(texts->free_name, sizeof(texts->free_name), "%s. %s", texts->beside, texts->keeps);
    snprintf(texts->erase_name, sizeof(texts->erase_name), data ? "Erase this disk. Deletes everything on it" : "Use the whole disk. The disk is empty");
    setup_disk_method_t method = answers->disk_method;
    methods[0] = (method_card_t){ "ic_fluent_split_vertical_24_regular", texts->beside, fits ? "Recommended" : NULL, texts->keeps, texts->free_name,
                                  method == SETUP_DISK_METHOD_FREE_SPACE, !fits, 0 };
    methods[1] = (method_card_t){ "ic_fluent_delete_20_regular", data ? "Erase this disk" : "Use the whole disk", fits ? NULL : data ? NULL : "Recommended",
                                  data ? "Deletes everything on it" : "The disk is empty", texts->erase_name, method == SETUP_DISK_METHOD_ERASE, 0, 0 };
    methods[2] = (method_card_t){ "ic_fluent_wrench_20_regular", "Manual partitioning", "Advanced", "Create, resize and format partitions",
                                  "Manual partitioning, advanced. Create, resize and format partitions", method == SETUP_DISK_METHOD_MANUAL, 0, 1 };
}

static void manual_open(disk_page_t *page, setup_answers_t *answers) {
    method_choose(page, answers, SETUP_DISK_METHOD_MANUAL);
    page->view = DISK_VIEW_MANUAL;
    page->view_changed = 1;
    page->selected = page->selected_free = -1;
}

/* "How should OcarinaOs use the <disk>?" and the three method cards; returns the y below them. */
static float methods_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_disk_t *disk, const toolkit_rectangle_t *area) {
    char question[TEXT_CAPACITY];
    snprintf(question, sizeof(question), "How should OcarinaOs use the %s?", disk->model);
    float y = area->y + toolkit_draw_text(canvas, &(toolkit_text_t){ question, area->x, area->y, SECTION_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY,
                                                                     area->width }) + SECTION_GAP;
    method_card_t methods[3];
    method_texts_t texts;
    methods_describe(disk, &wizard->answers, methods, &texts);
    float unit = (area->width - 2 * CARD_GAP) / (METHOD_FIRST_SHARE + 2), widths[3] = { unit * METHOD_FIRST_SHARE, unit, unit }, height = METHOD_MINIMUM;
    for (int index = 0; index < 3; index++) {
        float content = method_content_height(canvas, &methods[index], widths[index]) + 2 * CARD_PADDING_Y;
        if (content > height) height = content;
    }
    float x = area->x;
    for (int index = 0; index < 3; index++) {
        uint32_t state = method_card_draw(canvas, &methods[index], &(toolkit_rectangle_t){ x, y, widths[index], height });
        x += widths[index] + CARD_GAP;
        if (!(state & TOOLKIT_ACTIVATED)) continue;
        if (index == 2) manual_open(&page_state, &wizard->answers);
        else method_choose(&page_state, &wizard->answers, index == 0 ? SETUP_DISK_METHOD_FREE_SPACE : SETUP_DISK_METHOD_ERASE);
    }
    return y + height;
}

/* ── The method's detail: bars, split and erase confirmation ─────────────── */

/* "Now" or "After" in front of a bar; returns the bar's segment count. */
static int bar_row(toolkit_canvas_t *canvas, const char *label, const setup_partition_bar_t *bar, setup_bar_segment_t *placed) {
    float line = toolkit_text_line_height(canvas, BAR_LABEL_SIZE);
    toolkit_draw_text(canvas, &(toolkit_text_t){ label, bar->area.x - BAR_LABEL_WIDTH - BAR_LABEL_GAP, bar->area.y + (bar->area.height - line) / 2, BAR_LABEL_SIZE,
                                                 TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_SECONDARY, BAR_LABEL_WIDTH });
    return setup_partition_bar_draw(canvas, bar, placed);
}

/* The white handle at the left edge of the new root; dragging or the arrow keys change the size. */
static void split_handle(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_bar_segment_t *placed, int count) {
    int root = -1, before = -1;
    for (int index = 0; index < count; index++)
        if (placed[index].partition && placed[index].partition->action == SETUP_PARTITION_CREATE && placed[index].partition->mount == SETUP_MOUNT_ROOT) root = index;
    if (root < 0) return;
    if (root > 0 && !placed[root - 1].partition) before = root - 1;
    const toolkit_rectangle_t *root_area = &placed[root].area;
    float left = before >= 0 ? placed[before].area.x : root_area->x, right = root_area->x + root_area->width;
    float middle = root_area->y + root_area->height / 2;
    toolkit_rectangle_t hit = { root_area->x - HANDLE_HIT / 2, middle - HANDLE_HIT / 2, HANDLE_HIT, HANDLE_HIT };
    toolkit_next(canvas, &(toolkit_next_t){ .name = "OcarinaOs size. Use the arrow keys" });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ hit, TOOLKIT_REGION_FOCUSABLE | TOOLKIT_REGION_ADJUSTABLE, NULL, 0 });
    setup_answers_t *answers = &wizard->answers;
    const setup_disk_t *disk = disk_page_chosen(answers);
    int step = toolkit_region_last_step(canvas);
    if (step) ocarina_size_set(answers, step > 0 ? answers->ocarina_size + HANDLE_STEP : (answers->ocarina_size > HANDLE_STEP ? answers->ocarina_size - HANDLE_STEP : 0));
    if (state & TOOLKIT_DRAGGED) {
        float pointer_x, pointer_y;
        toolkit_pointer_position(canvas, &pointer_x, &pointer_y);
        float fraction = right > left ? (right - pointer_x) / (right - left) : 1;
        if (fraction < 0) fraction = 0;
        ocarina_size_set(answers, (uint64_t)(fraction * (float)free_space_room(disk)) / SETUP_GIBIBYTE_MEBIBYTES * SETUP_GIBIBYTE_MEBIBYTES);
    }
    if (step || (state & TOOLKIT_DRAGGED)) split_fields_update(&page_state, answers, disk);
    toolkit_rectangle_t handle = { root_area->x - HANDLE_WIDTH / 2, middle - HANDLE_HEIGHT / 2, HANDLE_WIDTH, HANDLE_HEIGHT };
    toolkit_draw_box(canvas, &(toolkit_box_t){ { handle.x - HANDLE_HALO, handle.y - HANDLE_HALO, handle.width + 2 * HANDLE_HALO, handle.height + 2 * HANDLE_HALO },
                                               HANDLE_WIDTH / 2 + HANDLE_HALO, HANDLE_HALO_COLOR, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ handle, HANDLE_WIDTH / 2, HANDLE_FILL, NULL, TOOLKIT_COLOR_ACCENT, HANDLE_STROKE });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &handle, HANDLE_WIDTH / 2);
}

typedef struct {
    const char *label, *name;
    char       *text;
} split_field_t;

/* "OcarinaOs gets [330] GB"; returns 1 when the number was edited, the right end in *x. */
static int split_field(toolkit_canvas_t *canvas, const split_field_t *field, float *x, float y) {
    float line = toolkit_text_line_height(canvas, SPLIT_LABEL_SIZE);
    toolkit_text_t label = { field->label, *x, y + (FIELD_HEIGHT - line) / 2, SPLIT_LABEL_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_draw_text(canvas, &label);
    *x += toolkit_text_width(canvas, &label) + SPLIT_LABEL_GAP;
    toolkit_next(canvas, &(toolkit_next_t){ .name = field->name });
    int changed = toolkit_text_field(canvas, &(toolkit_text_field_t){ { *x, y, FIELD_WIDTH, FIELD_HEIGHT }, field->text, DISK_NUMBER_CAPACITY, NULL, NULL, SPLIT_LABEL_SIZE });
    *x += FIELD_WIDTH + SPLIT_LABEL_GAP;
    toolkit_text_t unit = { "GB", *x, label.y, SPLIT_LABEL_SIZE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_draw_text(canvas, &unit);
    *x += toolkit_text_width(canvas, &unit);
    return changed;
}

static uint64_t typed_mebibytes(const char *text) {
    char *end;
    unsigned long long gigabytes = strtoull(text, &end, 10);
    return end == text ? 0 : (uint64_t)gigabytes * SETUP_GIBIBYTE_MEBIBYTES;
}

/* The two size fields and the hint at the right; the fields' text stays as typed while the size follows it. */
static float split_sizes(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_disk_t *disk, const toolkit_rectangle_t *area) {
    setup_answers_t *answers = &wizard->answers;
    uint64_t room = free_space_room(disk);
    float x = area->x, y = area->y;
    if (split_field(canvas, &(split_field_t){ "OcarinaOs gets", "OcarinaOs size in gigabytes", page_state.ocarina_size }, &x, y))
        ocarina_size_set(answers, typed_mebibytes(page_state.ocarina_size));
    x += SPLIT_GAP;
    uint64_t typed_free;
    if (split_field(canvas, &(split_field_t){ "Free space left", "Free space left in gigabytes", page_state.free_size }, &x, y) &&
        (typed_free = typed_mebibytes(page_state.free_size)) <= room)
        ocarina_size_set(answers, room - typed_free);
    char hint[TEXT_CAPACITY], size[SETUP_SIZE_TEXT_CAPACITY];
    setup_partition_size_text(room, size, sizeof(size));
    snprintf(hint, sizeof(hint), "Drag the handle or type a size. The free space holds %s, OcarinaOs needs at least 40 GB.", size);
    float hint_width = area->x + area->width - x - SPLIT_GAP, height = FIELD_HEIGHT;
    if (hint_width > SPLIT_HINT_WIDTH) hint_width = SPLIT_HINT_WIDTH;
    toolkit_text_t text = { hint, area->x + area->width - hint_width, y, SPLIT_HINT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, hint_width };
    if (hint_width < SPLIT_HINT_WIDTH / 2) {
        text.x = area->x;
        text.y = y + FIELD_HEIGHT + SPLIT_LABEL_GAP;
        text.maximum_width = area->width;
        return height + SPLIT_LABEL_GAP + toolkit_draw_text(canvas, &text);
    }
    float text_height = toolkit_text_height(canvas, &text);
    text.y = y + (FIELD_HEIGHT - text_height) / 2;
    toolkit_draw_text(canvas, &text);
    return text_height > height ? text_height : height;
}

/* An icon and text that wraps in its width; returns the height. */
static float note_draw(toolkit_canvas_t *canvas, const char *icon, const char *text, const toolkit_rectangle_t *area) {
    toolkit_text_t note = { text, area->x + NOTES_ICON + NOTES_ICON_GAP, area->y, NOTES_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY,
                            area->width - NOTES_ICON - NOTES_ICON_GAP };
    float line = toolkit_text_line_height(canvas, NOTES_SIZE);
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ icon, { area->x, area->y + (line - NOTES_ICON) / 2, NOTES_ICON, NOTES_ICON }, TOOLKIT_COLOR_TEXT_SECONDARY });
    return toolkit_draw_text(canvas, &note);
}

static float note_width(toolkit_canvas_t *canvas, const char *text) {
    toolkit_text_t note = { text, 0, 0, NOTES_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    return NOTES_ICON + NOTES_ICON_GAP + toolkit_text_width(canvas, &note);
}

/* The boot menu and the ESP notes under a line; side by side when both fit, else one under the other. */
static float method_notes(toolkit_canvas_t *canvas, const setup_disk_t *disk, const toolkit_rectangle_t *area) {
    char menu[TEXT_CAPACITY];
    const char *esp = setup_disk_free_space_overhead(disk) ? "A new 512 MB EFI partition is made in the free space." : "The existing EFI partition is reused, not erased.";
    snprintf(menu, sizeof(menu), "When the computer starts, a menu lets you choose %s or OcarinaOs.", disk->system[0] ? disk->system : "the other system");
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y + NOTES_TOP, area->width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    float y = area->y + NOTES_TOP + NOTES_PADDING_TOP, first = note_width(canvas, menu);
    if (first + NOTES_GAP + note_width(canvas, esp) <= area->width) {
        float height = note_draw(canvas, "ic_fluent_power_24_regular", menu, &(toolkit_rectangle_t){ area->x, y, first, 0 });
        note_draw(canvas, "ic_fluent_checkmark_20_regular", esp, &(toolkit_rectangle_t){ area->x + first + NOTES_GAP, y, area->width - first - NOTES_GAP, 0 });
        return NOTES_TOP + NOTES_PADDING_TOP + height;
    }
    y += note_draw(canvas, "ic_fluent_power_24_regular", menu, &(toolkit_rectangle_t){ area->x, y, area->width, 0 }) + NOTES_ROW_GAP;
    y += note_draw(canvas, "ic_fluent_checkmark_20_regular", esp, &(toolkit_rectangle_t){ area->x, y, area->width, 0 });
    return y - area->y;
}

/* "This will erase all data on the Samsung 990 PRO (1 TB)" with the "I understand, erase this disk" checkbox at the right. */
static float erase_confirmation(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_disk_t *disk, const toolkit_rectangle_t *area) {
    char title[TEXT_CAPACITY], text[TEXT_CAPACITY], size[SETUP_SIZE_TEXT_CAPACITY], used[SETUP_SIZE_TEXT_CAPACITY];
    uint64_t used_total = 0;
    for (int index = 0; index < disk->partition_count; index++) used_total += disk->partitions[index].used;
    setup_disk_size_text(disk->bytes, size, sizeof(size));
    setup_partition_size_text(used_total, used, sizeof(used));
    snprintf(title, sizeof(title), "This will erase all data on the %s (%s)", disk->model, size);
    if (disk->system[0]) snprintf(text, sizeof(text), "%s and %s of files on this disk will be deleted. This cannot be undone.", disk->system, used);
    else snprintf(text, sizeof(text), "Every partition and file on this disk will be deleted. This cannot be undone.");
    const char *label = "I understand, erase this disk";
    toolkit_text_t label_text = { label, 0, 0, CONFIRM_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float confirm_width = 2 * CONFIRM_PADDING_X + CONFIRM_BOX + CONFIRM_GAP + toolkit_text_width(canvas, &label_text);
    float confirm_height = 2 * CONFIRM_PADDING_Y + toolkit_text_line_height(canvas, CONFIRM_TEXT_SIZE);
    float text_x = area->x + ERASE_PADDING_X + ERASE_ICON + ERASE_GAP, text_width = area->x + area->width - ERASE_PADDING_X - confirm_width - ERASE_GAP - text_x;
    toolkit_text_t lines[2] = {
        { title, text_x, 0, CARD_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, text_width },
        { text, text_x, 0, CARD_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, text_width },
    };
    float content = lines_height(canvas, lines, 2), inner = content > confirm_height ? content : confirm_height;
    toolkit_rectangle_t box = { area->x, area->y + ERASE_TOP, area->width, inner + 2 * ERASE_PADDING_Y };
    toolkit_draw_box(canvas, &(toolkit_box_t){ box, ERASE_RADIUS, ERASE_FILL, NULL, ERASE_STROKE, 2 });
    float middle = box.y + box.height / 2;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_warning_24_color", { box.x + ERASE_PADDING_X, middle - ERASE_ICON / 2, ERASE_ICON, ERASE_ICON }, 0 });
    lines_draw(canvas, lines, 2, middle - content / 2);
    toolkit_rectangle_t confirm = { box.x + box.width - ERASE_PADDING_X - confirm_width, middle - confirm_height / 2, confirm_width, confirm_height };
    toolkit_draw_box(canvas, &(toolkit_box_t){ confirm, CONFIRM_RADIUS, CONFIRM_FILL, NULL, 0, 0 });
    toolkit_checkbox(canvas, &(toolkit_checkbox_t){ { confirm.x + CONFIRM_PADDING_X, confirm.y, confirm.width - 2 * CONFIRM_PADDING_X, confirm.height }, label,
                                                    &wizard->answers.erase_confirmed, 0, CONFIRM_TEXT_SIZE });
    return ERASE_TOP + box.height;
}

/* The bars of the chosen method; the free-space split or the erase confirmation under them. */
static float method_detail(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_disk_t *disk, const toolkit_rectangle_t *area) {
    setup_answers_t *answers = &wizard->answers;
    int erase = answers->disk_method == SETUP_DISK_METHOD_ERASE;
    float bar_x = area->x + DETAIL_PADDING_X + BAR_LABEL_WIDTH + BAR_LABEL_GAP, bar_width = area->x + area->width - DETAIL_PADDING_X - bar_x;
    float inner_x = area->x + DETAIL_PADDING_X, inner_width = area->width - 2 * DETAIL_PADDING_X, y = area->y + DETAIL_TOP + DETAIL_PADDING_Y;
    float top = area->y + DETAIL_TOP;
    toolkit_rectangle_t panel = { area->x, top, area->width, area->height };
    toolkit_draw_box(canvas, &(toolkit_box_t){ panel, CARD_RADIUS, TOOLKIT_COLOR_CARD, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    setup_partition_bar_t now = { { bar_x, y, bar_width, BAR_HEIGHT }, disk, disk->partitions, disk->partition_count, NULL, erase && disk_has_data(disk) };
    bar_row(canvas, "Now", &now, NULL);
    y += BAR_HEIGHT + BAR_GAP;
    setup_bar_segment_t placed[SETUP_BAR_SEGMENT_LIMIT];
    const setup_partition_plan_t *plan = &answers->partition_plan;
    setup_partition_bar_t after = { { bar_x, y, bar_width, BAR_HEIGHT }, disk, plan->partitions, plan->count, NULL, 0 };
    int count = bar_row(canvas, "After", &after, placed);
    y += BAR_HEIGHT;
    if (erase && disk_has_data(disk)) y += erase_confirmation(canvas, wizard, disk, &(toolkit_rectangle_t){ inner_x, y, inner_width, 0 });
    if (answers->disk_method == SETUP_DISK_METHOD_FREE_SPACE) {
        split_handle(canvas, wizard, placed, count);
        y += SPLIT_TOP;
        y += split_sizes(canvas, wizard, disk, &(toolkit_rectangle_t){ inner_x, y, inner_width, 0 });
        y += method_notes(canvas, disk, &(toolkit_rectangle_t){ inner_x, y, inner_width, 0 });
    }
    return y + DETAIL_PADDING_Y - area->y;
}

/* Why "Install beside" is not offered, and what to do about it. */
static float free_space_advice(toolkit_canvas_t *canvas, const setup_disk_t *disk, const toolkit_rectangle_t *area) {
    if (free_space_fits(disk) || !disk_has_data(disk)) return 0;
    char text[TEXT_CAPACITY * 2];
    if (disk->table != SETUP_TABLE_GPT) snprintf(text, sizeof(text), "Installing beside other systems needs a GPT disk. This disk uses an older partition table.");
    else snprintf(text, sizeof(text), "To install beside %s, first make at least 41 GB of unpartitioned space, for example with Shrink Volume in Windows Disk Management.",
                  disk->system[0] ? disk->system : "your files");
    return DETAIL_TOP + setup_hint_draw(canvas, "ic_fluent_info_20_regular", text, &(toolkit_rectangle_t){ area->x, area->y + DETAIL_TOP, area->width, 0 });
}

/* The detail panel's height comes from the last frame, so its background is drawn before its content. */
static float detail_height;

static void methods_view(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    const toolkit_rectangle_t *body = &layout->body;
    float y = setup_scroll_begin(canvas, &page_state.scroll, body);
    y = disks_draw(canvas, wizard, body->x, y, body->width);
    const setup_disk_t *disk = disk_page_chosen(&wizard->answers);
    if (disk) {
        y = methods_draw(canvas, wizard, disk, &(toolkit_rectangle_t){ body->x, y, body->width, 0 });
        y += free_space_advice(canvas, disk, &(toolkit_rectangle_t){ body->x, y, body->width, 0 });
        if (wizard->answers.disk_method != SETUP_DISK_METHOD_MANUAL) {
            float height = method_detail(canvas, wizard, disk, &(toolkit_rectangle_t){ body->x, y, body->width, detail_height });
            if (height - DETAIL_TOP != detail_height) { detail_height = height - DETAIL_TOP; toolkit_redraw_after(canvas, 0); }
            y += height;
        }
    }
    setup_scroll_end(canvas, &page_state.scroll, body, y);
    if (!disk) setup_footer_note(canvas, layout, "ic_fluent_info_20_regular", "No disk can take OcarinaOs: it needs a disk of at least 41 GB.");
    else if (wizard->answers.disk_method == SETUP_DISK_METHOD_ERASE && disk_has_data(disk) && !wizard->answers.erase_confirmed)
        setup_footer_note(canvas, layout, "ic_fluent_info_20_regular", "Tick “I understand, erase this disk” to continue.");
}

static void disk_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, const setup_layout_t *layout) {
    if (page_state.view_changed) {
        toolkit_focus_reset(canvas);
        page_state.scroll.offset = 0;
        page_state.view_changed = 0;
    }
    if (page_state.view == DISK_VIEW_MANUAL) disk_manual_draw(canvas, wizard, &page_state, layout);
    else methods_view(canvas, wizard, layout);
}

static int disk_can_continue(const setup_wizard_t *wizard) {
    const setup_answers_t *answers = &wizard->answers;
    const setup_disk_t *disk = disk_page_chosen(answers);
    if (!disk || !disk_usable(disk) || page_state.dialog.kind != DISK_DIALOG_NONE) return 0;
    char problem[TEXT_CAPACITY];
    switch (answers->disk_method) {
    case SETUP_DISK_METHOD_FREE_SPACE: return free_space_fits(disk) && answers->ocarina_size >= SETUP_ROOT_MINIMUM;
    case SETUP_DISK_METHOD_ERASE:      return answers->erase_confirmed || !disk_has_data(disk);
    case SETUP_DISK_METHOD_MANUAL:     return setup_plan_problem(&answers->partition_plan, problem, sizeof(problem)) == NULL;
    }
    return 0;
}

static int disk_key(setup_wizard_t *wizard, const toolkit_key_t *key) {
    if (page_state.dialog.kind != DISK_DIALOG_NONE) return disk_dialog_key(wizard, &page_state, key);
    if (page_state.view == DISK_VIEW_MANUAL) return disk_manual_key(wizard, &page_state, key);
    return 0;
}

/* Back from the editor returns to the method cards; the plan stays. */
static int disk_back(setup_wizard_t *wizard) {
    (void)wizard;
    if (page_state.view != DISK_VIEW_MANUAL) return 0;
    page_state.view = DISK_VIEW_METHODS;
    page_state.view_changed = 1;
    page_state.dialog.kind = DISK_DIALOG_NONE;
    return 1;
}

static void disk_heading(const setup_wizard_t *wizard, const char **title, const char **lead) {
    (void)wizard;
    if (page_state.view != DISK_VIEW_MANUAL) return;
    *title = "Manual partitioning";
    *lead = "For experts. Plan the partitions yourself. Nothing is written until you press Install on the summary page.";
}

const setup_page_t setup_page_disk = {
    .title = "Where should OcarinaOs go?",
    .lead = "Choose a disk, then how to use it. Nothing changes until you press Install on the summary page.",
    .draw = disk_draw,
    .key = disk_key,
    .can_continue = disk_can_continue,
    .enter = disk_enter,
    .heading = disk_heading,
    .back = disk_back,
};
