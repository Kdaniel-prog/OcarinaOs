/* distribution/desktop/setup_wizard/disk/disk_dialogs.c — the New, Format, Resize and New partition table dialogs of the partition editor (docs/design/setup-disk-format-mockup.png). */
#include "disk_page.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define DIALOG_WIDTH         760.0f
#define DIALOG_MARGIN        24.0f
#define DIALOG_RADIUS        12.0f
#define DIALOG_FILL          0xFA28282Cu   /* rgba(40, 40, 44, 0.98) */
#define HEADER_TOP           18.0f
#define HEADER_BOTTOM        6.0f
#define HEADER_LEFT          24.0f
#define HEADER_RIGHT         14.0f
#define HEADER_ICON          28.0f
#define HEADER_GAP           14.0f
#define TITLE_SIZE           21.0f
#define SUBTITLE_SIZE        14.0f
#define CLOSE_SIZE           44.0f
#define CLOSE_TOP            12.0f
#define BODY_PADDING_X       24.0f
#define BODY_PADDING_TOP     14.0f
#define BODY_PADDING_BOTTOM  22.0f
#define COLUMN_LEFT          250.0f
#define COLUMN_GAP           22.0f
#define FIELD_LABEL_SIZE     15.0f
#define FIELD_LABEL_GAP      8.0f
#define FIELD_HEIGHT         44.0f
#define FIELD_GAP            18.0f
#define HINT_TOP             6.0f
#define HINT_SIZE            14.0f
#define DANGER_TOP           18.0f
#define DANGER_PADDING_X     20.0f
#define DANGER_PADDING_Y     16.0f
#define DANGER_RADIUS        10.0f
#define DANGER_FILL          0x1AFF6373u
#define DANGER_STROKE        0xFFE5525Fu
#define DANGER_ICON          30.0f
#define DANGER_GAP           16.0f
#define DANGER_TITLE_SIZE    16.0f
#define DANGER_TEXT_SIZE     14.0f
#define PROBLEM_COLOR        0xFFFF99A4u
#define FOOTER_PADDING_X     24.0f
#define FOOTER_PADDING_Y     16.0f
#define FOOTER_FILL          0x26000000u
#define BUTTON_HEIGHT        44.0f
#define BUTTON_MINIMUM       128.0f
#define BUTTON_PADDING_X     24.0f
#define BUTTON_GAP           10.0f
#define BUTTON_TEXT_SIZE     15.0f
#define BUTTON_RADIUS        6.0f
#define EXT4_MINIMUM         1024           /* MiB */
#define TEXT_CAPACITY        192
#define FILESYSTEM_COUNT     3

static const toolkit_option_t filesystem_options[FILESYSTEM_COUNT] = {
    { "ext4", "Linux, best for OcarinaOs" },
    { "FAT32", "EFI partition, small USB sticks" },
    { "swap", "Extra memory for OcarinaOs" },
};
static const setup_filesystem_t filesystem_values[FILESYSTEM_COUNT] = { SETUP_FILESYSTEM_EXT4, SETUP_FILESYSTEM_FAT32, SETUP_FILESYSTEM_SWAP };

static int filesystem_index(setup_filesystem_t filesystem) {
    for (int index = 0; index < FILESYSTEM_COUNT; index++)
        if (filesystem_values[index] == filesystem) return index;
    return 0;
}

static uint64_t filesystem_minimum(setup_filesystem_t filesystem) {
    return filesystem == SETUP_FILESYSTEM_FAT32 ? SETUP_FAT32_MINIMUM : filesystem == SETUP_FILESYSTEM_SWAP ? SETUP_SWAP_MINIMUM : EXT4_MINIMUM;
}

/* Gigabytes with one decimal when the size is not whole: "520", "0.5". */
static void size_text(uint64_t mebibytes, char *text) {
    if (mebibytes % SETUP_GIBIBYTE_MEBIBYTES == 0) snprintf(text, DISK_NUMBER_CAPACITY, "%llu", (unsigned long long)(mebibytes / SETUP_GIBIBYTE_MEBIBYTES));
    else snprintf(text, DISK_NUMBER_CAPACITY, "%.1f", (double)mebibytes / SETUP_GIBIBYTE_MEBIBYTES);
}

static uint64_t size_typed(const char *text) {
    char *end;
    double gigabytes = strtod(text, &end);
    if (end == text || gigabytes <= 0) return 0;
    return (uint64_t)(gigabytes * SETUP_GIBIBYTE_MEBIBYTES + 0.5);
}

static int plan_has_mount(const setup_partition_plan_t *plan, setup_mount_t mount) {
    for (int index = 0; index < plan->count; index++)
        if (plan->partitions[index].action != SETUP_PARTITION_DELETE && plan->partitions[index].mount == mount) return 1;
    return 0;
}

/* How far a new partition may grow: up to the next planned partition or the disk's end. */
static uint64_t room_after(const setup_partition_plan_t *plan, const setup_disk_t *disk, int index) {
    const setup_partition_t *partition = &plan->partitions[index];
    uint64_t end = disk->usable_end;
    for (int other = 0; other < plan->count; other++) {
        const setup_partition_t *next = &plan->partitions[other];
        if (other != index && next->action != SETUP_PARTITION_DELETE && next->start >= partition->start + partition->size && next->start < end) end = next->start;
    }
    return end - partition->start;
}

void disk_dialog_open(disk_page_t *page, const setup_answers_t *answers, disk_dialog_kind_t kind) {
    const setup_partition_plan_t *plan = &answers->partition_plan;
    disk_dialog_t *dialog = &page->dialog;
    *dialog = (disk_dialog_t){ .kind = kind, .partition = page->selected, .fresh = 1 };
    const setup_partition_t *partition = page->selected >= 0 ? &plan->partitions[page->selected] : NULL;
    if (kind == DISK_DIALOG_NEW) {
        setup_region_t regions[SETUP_PARTITION_LIMIT + 1];
        int count = setup_plan_free_regions(plan, disk_page_chosen(answers), regions, SETUP_PARTITION_LIMIT + 1);
        if (page->selected_free < 0 || page->selected_free >= count) { dialog->kind = DISK_DIALOG_NONE; return; }
        dialog->region = regions[page->selected_free];
        int needs_esp = !plan_has_mount(plan, SETUP_MOUNT_EFI) && plan_has_mount(plan, SETUP_MOUNT_ROOT);
        dialog->mount = needs_esp ? SETUP_MOUNT_EFI : plan_has_mount(plan, SETUP_MOUNT_ROOT) ? SETUP_MOUNT_NONE : SETUP_MOUNT_ROOT;
        dialog->filesystem = filesystem_index(needs_esp ? SETUP_FILESYSTEM_FAT32 : SETUP_FILESYSTEM_EXT4);
        uint64_t size = needs_esp && dialog->region.size > SETUP_ESP_SIZE ? SETUP_ESP_SIZE : dialog->region.size;
        size_text(size, dialog->size);
    } else if (partition && (kind == DISK_DIALOG_FORMAT || kind == DISK_DIALOG_RESIZE)) {
        int creatable = partition->filesystem == SETUP_FILESYSTEM_EXT4 || partition->filesystem == SETUP_FILESYSTEM_FAT32 || partition->filesystem == SETUP_FILESYSTEM_SWAP;
        dialog->filesystem = filesystem_index(creatable ? partition->filesystem : SETUP_FILESYSTEM_EXT4);
        snprintf(dialog->label, sizeof(dialog->label), "%s", partition->label);
        size_text(partition->size, dialog->size);
    } else if (kind != DISK_DIALOG_TABLE) dialog->kind = DISK_DIALOG_NONE;
}

/* ── Checks and applying ────────────────────────────────────────────────── */

/* What keeps the dialog's button disabled, in words; NULL when it can be applied. */
static const char *dialog_problem(const disk_page_t *page, const setup_answers_t *answers, char *text) {
    const disk_dialog_t *dialog = &page->dialog;
    if (dialog->kind != DISK_DIALOG_NEW && dialog->kind != DISK_DIALOG_RESIZE) return NULL;
    uint64_t maximum = dialog->kind == DISK_DIALOG_NEW ? dialog->region.size : room_after(&answers->partition_plan, disk_page_chosen(answers), dialog->partition);
    uint64_t minimum = filesystem_minimum(dialog->kind == DISK_DIALOG_NEW ? filesystem_values[dialog->filesystem]
                                                                          : answers->partition_plan.partitions[dialog->partition].filesystem);
    uint64_t size = size_typed(dialog->size);
    if (size >= minimum && size <= maximum) return NULL;
    char low[DISK_NUMBER_CAPACITY], high[DISK_NUMBER_CAPACITY];
    size_text(minimum, low);
    size_text(maximum, high);
    snprintf(text, TEXT_CAPACITY, "Type a size from %s to %s GB.", low, high);
    return text;
}

static void new_apply(disk_page_t *page, setup_partition_plan_t *plan) {
    const disk_dialog_t *dialog = &page->dialog;
    if (plan->count >= SETUP_PARTITION_LIMIT) return;
    setup_mount_t mount = (setup_mount_t)dialog->mount;
    setup_filesystem_t filesystem = filesystem_values[dialog->filesystem];
    setup_partition_t partition = { .action = SETUP_PARTITION_CREATE, .start = dialog->region.start, .size = size_typed(dialog->size), .filesystem = filesystem,
                                    .mount = filesystem == SETUP_FILESYSTEM_SWAP ? SETUP_MOUNT_NONE : mount,
                                    .kind = mount == SETUP_MOUNT_EFI ? SETUP_PARTITION_ESP : SETUP_PARTITION_DATA };
    static const char *const names[] = { [SETUP_MOUNT_NONE] = "New partition", [SETUP_MOUNT_ROOT] = "OcarinaOs", [SETUP_MOUNT_HOME] = "Home",
                                         [SETUP_MOUNT_EFI] = "EFI system partition" };
    snprintf(partition.name, sizeof(partition.name), "%s", filesystem == SETUP_FILESYSTEM_SWAP ? "Swap" : names[partition.mount]);
    snprintf(partition.label, sizeof(partition.label), "%s", dialog->label);
    plan->partitions[plan->count++] = partition;
    setup_plan_sort(plan);
    for (int index = 0; index < plan->count; index++)
        if (plan->partitions[index].action == SETUP_PARTITION_CREATE && plan->partitions[index].start == partition.start) page->selected = index;
    page->selected_free = -1;
}

static void format_apply(const disk_dialog_t *dialog, setup_partition_t *partition) {
    partition->filesystem = filesystem_values[dialog->filesystem];
    if (partition->action == SETUP_PARTITION_KEEP) partition->action = SETUP_PARTITION_FORMAT;
    if (partition->filesystem == SETUP_FILESYSTEM_SWAP) partition->mount = SETUP_MOUNT_NONE;
    snprintf(partition->label, sizeof(partition->label), "%s", dialog->label);
}

/* A new GPT: the partitions made in the editor go, the ones on the disk stay listed as deleted. */
static void table_apply(disk_page_t *page, setup_partition_plan_t *plan) {
    int kept = 0;
    for (int index = 0; index < plan->count; index++) {
        if (plan->partitions[index].action == SETUP_PARTITION_CREATE) continue;
        plan->partitions[kept] = plan->partitions[index];
        plan->partitions[kept].action = SETUP_PARTITION_DELETE;
        plan->partitions[kept++].mount = SETUP_MOUNT_NONE;
    }
    plan->count = kept;
    plan->new_table = 1;
    page->selected = -1;
    page->selected_free = 0;
}

static void dialog_apply(disk_page_t *page, setup_answers_t *answers) {
    setup_partition_plan_t *plan = &answers->partition_plan;
    disk_dialog_t *dialog = &page->dialog;
    char problem[TEXT_CAPACITY];
    if (dialog_problem(page, answers, problem)) return;
    switch (dialog->kind) {
    case DISK_DIALOG_NEW:    new_apply(page, plan); break;
    case DISK_DIALOG_FORMAT: format_apply(dialog, &plan->partitions[dialog->partition]); break;
    case DISK_DIALOG_RESIZE: plan->partitions[dialog->partition].size = size_typed(dialog->size); break;
    case DISK_DIALOG_TABLE:  table_apply(page, plan); break;
    case DISK_DIALOG_NONE:   break;
    }
    dialog->kind = DISK_DIALOG_NONE;
}

/* ── Drawing ────────────────────────────────────────────────────────────── */

typedef struct {
    const char *icon, *confirm, *confirm_icon;
    int         danger;
    char        title[TEXT_CAPACITY], subtitle[TEXT_CAPACITY], confirm_text[TEXT_CAPACITY];
    char        warning_title[TEXT_CAPACITY], warning_text[TEXT_CAPACITY];   /* the red box; empty when nothing is lost */
} dialog_texts_t;

/* "Windows 11 and 410 GB of files" in the red box when a format or a new table destroys data. */
static void loss_describe(const setup_partition_t *partition, const setup_disk_t *disk, dialog_texts_t *texts) {
    char used[SETUP_SIZE_TEXT_CAPACITY];
    if (!partition) {
        uint64_t total = 0;
        for (int index = 0; index < disk->partition_count; index++) total += disk->partitions[index].used;
        setup_partition_size_text(total, used, sizeof(used));
        snprintf(texts->warning_title, TEXT_CAPACITY, "Deletes every partition on the %s", disk->model);
        snprintf(texts->warning_text, TEXT_CAPACITY, "%s%s%s of files will be deleted when you press Install. This cannot be undone.",
                 disk->system[0] ? disk->system : "", disk->system[0] ? " and " : "", used);
        return;
    }
    if (partition->action == SETUP_PARTITION_CREATE || (!partition->used && partition->kind != SETUP_PARTITION_ESP)) return;
    setup_partition_size_text(partition->used, used, sizeof(used));
    int windows = strstr(partition->name, "Windows") != NULL;
    snprintf(texts->warning_title, TEXT_CAPACITY, "Deletes %s and %s of files", windows ? disk->system : partition->name, used);
    snprintf(texts->warning_text, TEXT_CAPACITY, "%s", windows ? "Windows will no longer start. This cannot be undone."
                                                               : partition->kind == SETUP_PARTITION_ESP ? "Systems that start from it will no longer start. This cannot be undone."
                                                                                                        : "This cannot be undone.");
}

static void dialog_describe(const disk_page_t *page, const setup_answers_t *answers, dialog_texts_t *texts) {
    const disk_dialog_t *dialog = &page->dialog;
    const setup_disk_t *disk = disk_page_chosen(answers);
    const setup_partition_t *partition = dialog->partition >= 0 ? &answers->partition_plan.partitions[dialog->partition] : NULL;
    char size[SETUP_SIZE_TEXT_CAPACITY];
    *texts = (dialog_texts_t){ .confirm_icon = NULL };
    switch (dialog->kind) {
    case DISK_DIALOG_NEW:
        setup_partition_size_text(dialog->region.size, size, sizeof(size));
        texts->icon = "ic_fluent_add_20_regular";
        snprintf(texts->title, TEXT_CAPACITY, "New partition");
        snprintf(texts->subtitle, TEXT_CAPACITY, "In %s of free space on the %s", size, disk->model);
        texts->confirm = "Create";
        break;
    case DISK_DIALOG_FORMAT: {
        setup_partition_size_text(partition->size, size, sizeof(size));
        texts->icon = "ic_fluent_eraser_20_regular";
        snprintf(texts->title, TEXT_CAPACITY, "Format %s", partition->name);
        snprintf(texts->subtitle, TEXT_CAPACITY, "%s · %s · %s on the %s", partition->action == SETUP_PARTITION_CREATE ? "New" : partition->device,
                 setup_filesystem_name(partition->previous_filesystem ? partition->previous_filesystem : partition->filesystem), size, disk->model);
        loss_describe(partition, disk, texts);
        const char *drive = strstr(partition->name, ":)");
        if (drive && drive - partition->name >= 1) snprintf(texts->confirm_text, TEXT_CAPACITY, "Format %c:", drive[-1]);
        else snprintf(texts->confirm_text, TEXT_CAPACITY, "Format");
        texts->confirm = texts->confirm_text;
        texts->confirm_icon = "ic_fluent_eraser_20_regular";
        texts->danger = texts->warning_title[0] != '\0';
        break;
    }
    case DISK_DIALOG_RESIZE:
        setup_partition_size_text(partition->size, size, sizeof(size));
        texts->icon = "ic_fluent_resize_20_regular";
        snprintf(texts->title, TEXT_CAPACITY, "Resize %s", partition->name);
        snprintf(texts->subtitle, TEXT_CAPACITY, "%s now, on the %s", size, disk->model);
        texts->confirm = "Resize";
        break;
    case DISK_DIALOG_TABLE:
        setup_disk_size_text(disk->bytes, size, sizeof(size));
        texts->icon = "ic_fluent_table_add_20_regular";
        snprintf(texts->title, TEXT_CAPACITY, "New partition table");
        snprintf(texts->subtitle, TEXT_CAPACITY, "%s · %s", disk->model, size);
        if (disk->partition_count) loss_describe(NULL, disk, texts);
        texts->confirm = "Erase the disk";
        texts->danger = disk->partition_count > 0;
        break;
    case DISK_DIALOG_NONE:
        break;
    }
}

/* A drawing pass that only measures when draw is 0: widgets record regions only while drawing. */
typedef struct {
    toolkit_canvas_t *canvas;
    int               draw;
} pass_t;

static float field_label(const pass_t *pass, const char *label, float x, float y) {
    toolkit_text_t text = { label, x, y, FIELD_LABEL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    if (pass->draw) toolkit_draw_text(pass->canvas, &text);
    return toolkit_text_line_height(pass->canvas, FIELD_LABEL_SIZE) + FIELD_LABEL_GAP;
}

static float hint(const pass_t *pass, const char *text, const toolkit_rectangle_t *area, toolkit_color_t color) {
    toolkit_text_t line = { text, area->x, area->y + HINT_TOP, HINT_SIZE, TOOLKIT_WEIGHT_REGULAR, color, area->width };
    return HINT_TOP + (pass->draw ? toolkit_draw_text(pass->canvas, &line) : toolkit_text_height(pass->canvas, &line));
}

static float danger_box(const pass_t *pass, const dialog_texts_t *texts, const toolkit_rectangle_t *area) {
    if (!texts->warning_title[0]) return 0;
    float text_x = area->x + DANGER_PADDING_X + DANGER_ICON + DANGER_GAP, width = area->x + area->width - DANGER_PADDING_X - text_x;
    toolkit_text_t title = { texts->warning_title, text_x, 0, DANGER_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width };
    toolkit_text_t text = { texts->warning_text, text_x, 0, DANGER_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width };
    float content = toolkit_text_height(pass->canvas, &title) + toolkit_text_height(pass->canvas, &text);
    toolkit_rectangle_t box = { area->x, area->y + DANGER_TOP, area->width, content + 2 * DANGER_PADDING_Y };
    if (pass->draw) {
        toolkit_draw_box(pass->canvas, &(toolkit_box_t){ box, DANGER_RADIUS, DANGER_FILL, NULL, DANGER_STROKE, 2 });
        float middle = box.y + box.height / 2;
        toolkit_draw_icon(pass->canvas, &(toolkit_icon_t){ "ic_fluent_warning_24_color", { box.x + DANGER_PADDING_X, middle - DANGER_ICON / 2, DANGER_ICON, DANGER_ICON }, 0 });
        title.y = middle - content / 2;
        text.y = title.y + toolkit_draw_text(pass->canvas, &title);
        toolkit_draw_text(pass->canvas, &text);
    }
    return DANGER_TOP + box.height;
}

static float text_input(const pass_t *pass, const toolkit_text_field_t *field, const char *name) {
    if (!pass->draw) return FIELD_HEIGHT;
    toolkit_next(pass->canvas, &(toolkit_next_t){ .name = name });
    toolkit_text_field(pass->canvas, field);
    return FIELD_HEIGHT;
}

static float choice_input(const pass_t *pass, const toolkit_dropdown_t *dropdown, const char *name) {
    if (!pass->draw) return FIELD_HEIGHT;
    toolkit_next(pass->canvas, &(toolkit_next_t){ .name = name });
    toolkit_dropdown(pass->canvas, dropdown);
    return FIELD_HEIGHT;
}

typedef struct {
    disk_page_t        *page;
    const setup_answers_t *answers;
    const dialog_texts_t  *texts;
} dialog_context_t;

/* The size field with its range or problem under it; returns its height. */
static float size_block(const pass_t *pass, const dialog_context_t *context, const toolkit_rectangle_t *area) {
    disk_dialog_t *dialog = &context->page->dialog;
    float y = area->y + field_label(pass, "Size in GB", area->x, area->y);
    y += text_input(pass, &(toolkit_text_field_t){ { area->x, y, area->width, FIELD_HEIGHT }, dialog->size, DISK_NUMBER_CAPACITY, NULL, NULL, FIELD_LABEL_SIZE }, "Size in gigabytes");
    char problem[TEXT_CAPACITY];
    const char *text = dialog_problem(context->page, context->answers, problem);
    y += hint(pass, text ? text : "Sizes are in gigabytes: 0.5 is 512 MB.", &(toolkit_rectangle_t){ area->x, y, area->width, 0 },
              text ? PROBLEM_COLOR : TOOLKIT_COLOR_TEXT_SECONDARY);
    return y - area->y;
}

static float label_block(const pass_t *pass, const dialog_context_t *context, const toolkit_rectangle_t *area) {
    disk_dialog_t *dialog = &context->page->dialog;
    float y = area->y + field_label(pass, "Label", area->x, area->y);
    y += text_input(pass, &(toolkit_text_field_t){ { area->x, y, area->width, FIELD_HEIGHT }, dialog->label, SETUP_PARTITION_TEXT_CAPACITY, "No label", NULL,
                                                   FIELD_LABEL_SIZE }, "Label");
    y += hint(pass, "The name shown in File Explorer", &(toolkit_rectangle_t){ area->x, y, area->width, 0 }, TOOLKIT_COLOR_TEXT_SECONDARY);
    return y - area->y;
}

static float filesystem_block(const pass_t *pass, const dialog_context_t *context, const toolkit_rectangle_t *area) {
    float y = area->y + field_label(pass, "File system", area->x, area->y);
    y += choice_input(pass, &(toolkit_dropdown_t){ { area->x, y, area->width, FIELD_HEIGHT }, filesystem_options, FILESYSTEM_COUNT, &context->page->dialog.filesystem },
                      "File system");
    return y - area->y;
}

static float mount_block(const pass_t *pass, const dialog_context_t *context, const toolkit_rectangle_t *area) {
    float y = area->y + field_label(pass, "Mount point", area->x, area->y);
    y += choice_input(pass, &(toolkit_dropdown_t){ { area->x, y, area->width, FIELD_HEIGHT }, disk_mount_options, DISK_MOUNT_OPTION_COUNT, &context->page->dialog.mount },
                      "Mount point");
    return y - area->y;
}

/* The fields in two columns (.setup-dialog-body), one under the other when the dialog is narrow; returns the body's height. */
static float body_flow(const pass_t *pass, const dialog_context_t *context, const toolkit_rectangle_t *area) {
    disk_dialog_kind_t kind = context->page->dialog.kind;
    float left_width = COLUMN_LEFT, right_x = area->x + COLUMN_LEFT + COLUMN_GAP, right_width = area->width - COLUMN_LEFT - COLUMN_GAP;
    if (right_width < COLUMN_LEFT) { left_width = right_width = area->width; right_x = area->x; }
    int stacked = right_x == area->x;
    float left = 0, right = 0;
    if (kind == DISK_DIALOG_NEW) {
        left = filesystem_block(pass, context, &(toolkit_rectangle_t){ area->x, area->y, left_width, 0 }) + FIELD_GAP;
        left += mount_block(pass, context, &(toolkit_rectangle_t){ area->x, area->y + left, left_width, 0 });
    } else if (kind == DISK_DIALOG_FORMAT) left = filesystem_block(pass, context, &(toolkit_rectangle_t){ area->x, area->y, left_width, 0 });
    float right_top = area->y + (stacked && left > 0 ? left + FIELD_GAP : 0);
    if (kind == DISK_DIALOG_NEW) right = size_block(pass, context, &(toolkit_rectangle_t){ right_x, right_top, right_width, 0 }) + FIELD_GAP;
    if (kind == DISK_DIALOG_RESIZE) right = size_block(pass, context, &(toolkit_rectangle_t){ area->x, area->y, area->width, 0 });
    if (kind == DISK_DIALOG_NEW || kind == DISK_DIALOG_FORMAT)
        right += label_block(pass, context, &(toolkit_rectangle_t){ right_x, right_top + right, right_width, 0 });
    if (kind == DISK_DIALOG_TABLE) {
        right = hint(pass, "A new, empty GPT partition table replaces every partition on the disk. Nothing is written until you press Install.",
                     &(toolkit_rectangle_t){ area->x, area->y, area->width, 0 }, TOOLKIT_COLOR_TEXT_SECONDARY);
        right_x = area->x;
        right_width = area->width;
    }
    right += danger_box(pass, context->texts, &(toolkit_rectangle_t){ right_x, right_top + right, right_width, 0 });
    float total = (right_top - area->y) + right;
    return total > left ? total : left;
}

static float header_flow(const pass_t *pass, const dialog_texts_t *texts, const toolkit_rectangle_t *dialog) {
    float text_x = dialog->x + HEADER_LEFT + HEADER_ICON + HEADER_GAP, width = dialog->x + dialog->width - HEADER_RIGHT - CLOSE_SIZE - HEADER_GAP - text_x;
    toolkit_text_t title = { texts->title, text_x, dialog->y + HEADER_TOP, TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width };
    toolkit_text_t subtitle = { texts->subtitle, text_x, 0, SUBTITLE_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width };
    float content = toolkit_text_height(pass->canvas, &title) + toolkit_text_height(pass->canvas, &subtitle);
    if (pass->draw) {
        float middle = dialog->y + HEADER_TOP + content / 2;
        toolkit_draw_icon(pass->canvas, &(toolkit_icon_t){ texts->icon, { dialog->x + HEADER_LEFT, middle - HEADER_ICON / 2, HEADER_ICON, HEADER_ICON }, TOOLKIT_COLOR_TEXT_PRIMARY });
        subtitle.y = title.y + toolkit_draw_text(pass->canvas, &title);
        toolkit_draw_text(pass->canvas, &subtitle);
    }
    return HEADER_TOP + (content > HEADER_ICON ? content : HEADER_ICON) + HEADER_BOTTOM;
}

static float button_width(toolkit_canvas_t *canvas, const char *label, const char *icon) {
    toolkit_text_t text = { label, 0, 0, BUTTON_TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float width = toolkit_text_width(canvas, &text) + 2 * BUTTON_PADDING_X + (icon ? BUTTON_TEXT_SIZE + BUTTON_GAP : 0);
    return width > BUTTON_MINIMUM ? width : BUTTON_MINIMUM;
}

/* Cancel and the dialog's button; returns 1 to apply, -1 to cancel, 0 otherwise. */
static int footer_draw(toolkit_canvas_t *canvas, const dialog_context_t *context, const toolkit_rectangle_t *footer) {
    const dialog_texts_t *texts = context->texts;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *footer, DIALOG_RADIUS, FOOTER_FILL, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { footer->x, footer->y, footer->width, DIALOG_RADIUS }, 0, FOOTER_FILL, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { footer->x, footer->y, footer->width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    float confirm_width = button_width(canvas, texts->confirm, texts->confirm_icon), cancel_width = button_width(canvas, "Cancel", NULL);
    float y = footer->y + FOOTER_PADDING_Y, right = footer->x + footer->width - FOOTER_PADDING_X;
    char problem[TEXT_CAPACITY];
    toolkit_button_t confirm = { { right - confirm_width, y, confirm_width, BUTTON_HEIGHT }, texts->confirm, texts->confirm_icon,
                                 texts->danger ? TOOLKIT_BUTTON_DANGER : TOOLKIT_BUTTON_ACCENT, BUTTON_TEXT_SIZE, BUTTON_RADIUS,
                                 dialog_problem(context->page, context->answers, problem) != NULL, 1 };
    toolkit_button_t cancel = { { confirm.area.x - BUTTON_GAP - cancel_width, y, cancel_width, BUTTON_HEIGHT }, "Cancel", NULL, TOOLKIT_BUTTON_STANDARD,
                                BUTTON_TEXT_SIZE, BUTTON_RADIUS, 0, 0 };
    if (toolkit_button(canvas, &cancel)) return -1;
    return toolkit_button(canvas, &confirm) ? 1 : 0;
}

void disk_dialog_draw(toolkit_canvas_t *canvas, setup_wizard_t *wizard, disk_page_t *page) {
    if (page->dialog.kind == DISK_DIALOG_NONE) return;
    dialog_texts_t texts;
    dialog_describe(page, &wizard->answers, &texts);
    dialog_context_t context = { page, &wizard->answers, &texts };
    toolkit_modal_begin(canvas);
    float canvas_width = toolkit_canvas_width(canvas), width = canvas_width - 2 * DIALOG_MARGIN < DIALOG_WIDTH ? canvas_width - 2 * DIALOG_MARGIN : DIALOG_WIDTH;
    toolkit_rectangle_t dialog = { (canvas_width - width) / 2, 0, width, 0 };
    pass_t measure = { canvas, 0 }, draw = { canvas, 1 };
    float header = header_flow(&measure, &texts, &dialog);
    toolkit_rectangle_t body = { dialog.x + BODY_PADDING_X, 0, width - 2 * BODY_PADDING_X, 0 };
    float body_height = body_flow(&measure, &context, &body), footer_height = BUTTON_HEIGHT + 2 * FOOTER_PADDING_Y;
    dialog.height = header + BODY_PADDING_TOP + body_height + BODY_PADDING_BOTTOM + footer_height;
    dialog.y = (toolkit_canvas_height(canvas) - dialog.height) / 2;
    if (dialog.y < DIALOG_MARGIN) dialog.y = DIALOG_MARGIN;
    toolkit_draw_box(canvas, &(toolkit_box_t){ dialog, DIALOG_RADIUS, DIALOG_FILL, NULL, TOOLKIT_COLOR_STROKE_CONTROL, 1 });
    header_flow(&draw, &texts, &dialog);
    toolkit_button_t close = { { dialog.x + dialog.width - HEADER_RIGHT - CLOSE_SIZE, dialog.y + CLOSE_TOP, CLOSE_SIZE, CLOSE_SIZE }, NULL, "ic_fluent_dismiss_16_regular",
                               TOOLKIT_BUTTON_STANDARD, 0, BUTTON_RADIUS, 0, 0 };
    if (page->dialog.fresh) { toolkit_focus_next(canvas); page->dialog.fresh = 0; }
    body.y = dialog.y + header + BODY_PADDING_TOP;
    body_flow(&draw, &context, &body);
    int result = footer_draw(canvas, &context, &(toolkit_rectangle_t){ dialog.x, dialog.y + dialog.height - footer_height, dialog.width, footer_height });
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Close" });
    if (toolkit_button(canvas, &close) || result < 0) page->dialog.kind = DISK_DIALOG_NONE;
    else if (result > 0) dialog_apply(page, &wizard->answers);
}

int disk_dialog_key(setup_wizard_t *wizard, disk_page_t *page, const toolkit_key_t *key) {
    if (key->keysym == XKB_KEY_Escape) { page->dialog.kind = DISK_DIALOG_NONE; return 1; }
    if (key->keysym == XKB_KEY_Return || key->keysym == XKB_KEY_KP_Enter) { dialog_apply(page, &wizard->answers); return 1; }
    return 0;
}
