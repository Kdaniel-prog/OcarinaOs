/* distribution/desktop/setup_wizard/disk/disk_bar.c — the partition bars of the Disk page and the partition editor (docs/design/mockups.css .partition-bar). */
#include "disk.h"
#include <stdio.h>
#include <string.h>

#define SEGMENT_GAP          3.0f
#define SEGMENT_RADIUS       4.0f
#define SEGMENT_PADDING_X    12.0f
#define SEGMENT_MINIMUM      28.0f
#define SEGMENT_LABELLED     56.0f        /* "EFI" fits */
#define TITLE_SIZE           14.0f
#define DETAIL_SIZE          12.8f
#define ESP_COLOR            0xFF8C52FFu
#define RESERVED_COLOR       0xFF5E5873u
#define USED_COLOR           0xFF56657Au
#define FREE_PART_COLOR      0xFF3B414Bu
#define RECOVERY_COLOR       0xFF6B5F4Au
#define UNALLOCATED_COLOR    0x14FFFFFFu
#define OCARINA_START        0xFF2E8FC7u
#define DETAIL_COLOR         0xBFFFFFFFu
#define OCARINA_DETAIL_COLOR 0xCC002A3Du
#define ERASED_ALPHA_SHIFT   1            /* .partition-bar.erased: half opacity */
#define STRIKE_HEIGHT        1.0f
#define SELECTED_STROKE      2.0f
#define TEXT_CAPACITY        96

typedef struct {
    const setup_partition_t *partition;   /* NULL: unallocated space */
    uint64_t                 start, size;
} segment_t;

static int is_ocarina(const setup_partition_t *partition) {
    return partition->action == SETUP_PARTITION_CREATE && partition->mount == SETUP_MOUNT_ROOT;
}

/* The bar's pieces in disk order: the kept and new partitions and the unallocated space between them. */
static int segments_collect(const setup_partition_bar_t *bar, segment_t *segments) {
    int count = 0;
    uint64_t cursor = bar->disk->usable_start;
    for (int index = 0; index <= bar->count && count < SETUP_BAR_SEGMENT_LIMIT - 1; index++) {
        const setup_partition_t *partition = index < bar->count ? &bar->partitions[index] : NULL;
        if (partition && partition->action == SETUP_PARTITION_DELETE) continue;
        uint64_t end = partition ? partition->start : bar->disk->usable_end;
        if (end > cursor && (end - cursor) * SETUP_BAR_VISIBLE_FREE > bar->disk->usable_end) segments[count++] = (segment_t){ NULL, cursor, end - cursor };
        if (!partition) break;
        segments[count++] = (segment_t){ partition, partition->start, partition->size };
        if (partition->start + partition->size > cursor) cursor = partition->start + partition->size;
    }
    return count;
}

/* Widths proportional to size, but never below the minimum; the rest of the width is shared by the larger pieces. */
static void widths_compute(const segment_t *segments, int count, float width, float *widths) {
    uint64_t total = 0, large_total = 0;
    for (int index = 0; index < count; index++) total += segments[index].size;
    float room = width - SEGMENT_GAP * (float)(count - 1), fixed = 0;
    for (int index = 0; index < count; index++) {
        float natural = total ? room * (float)segments[index].size / (float)total : 0;
        float minimum = segments[index].partition && segments[index].partition->kind == SETUP_PARTITION_ESP ? SEGMENT_LABELLED : SEGMENT_MINIMUM;
        widths[index] = natural < minimum ? minimum : -1;
        if (widths[index] > 0) fixed += widths[index];
        else large_total += segments[index].size;
    }
    for (int index = 0; index < count; index++)
        if (widths[index] < 0) widths[index] = large_total ? (room - fixed) * (float)segments[index].size / (float)large_total : 0;
}

static void segment_texts(const segment_t *segment, char *title, char *detail) {
    char size[SETUP_SIZE_TEXT_CAPACITY], used[SETUP_SIZE_TEXT_CAPACITY];
    const setup_partition_t *partition = segment->partition;
    setup_partition_size_text(segment->size, size, sizeof(size));
    if (!partition) { snprintf(title, TEXT_CAPACITY, "Free space"); snprintf(detail, TEXT_CAPACITY, "%s", size); return; }
    if (partition->kind == SETUP_PARTITION_ESP) {
        snprintf(title, TEXT_CAPACITY, partition->action == SETUP_PARTITION_CREATE ? "EFI · FAT32" : "EFI");
        snprintf(detail, TEXT_CAPACITY, "%s", partition->action == SETUP_PARTITION_CREATE ? size : "");
        return;
    }
    if (partition->kind == SETUP_PARTITION_MICROSOFT_RESERVED) { title[0] = detail[0] = '\0'; return; }
    if (partition->kind == SETUP_PARTITION_RECOVERY) { snprintf(title, TEXT_CAPACITY, "Recovery"); snprintf(detail, TEXT_CAPACITY, "%s", size); return; }
    snprintf(title, TEXT_CAPACITY, "%s · %s", partition->name, setup_filesystem_name(partition->filesystem));
    if (is_ocarina(partition)) snprintf(detail, TEXT_CAPACITY, "%s · new", size);
    else if (partition->action == SETUP_PARTITION_CREATE || partition->action == SETUP_PARTITION_FORMAT) snprintf(detail, TEXT_CAPACITY, "%s · formatted", size);
    else if (partition->used) { setup_partition_size_text(partition->used, used, sizeof(used)); snprintf(detail, TEXT_CAPACITY, "%s · %s used", size, used); }
    else snprintf(detail, TEXT_CAPACITY, "%s", size);
}

static toolkit_color_t faded(toolkit_color_t color, int erased) {
    return erased ? ((color >> 24 >> ERASED_ALPHA_SHIFT) << 24) | (color & 0x00FFFFFFu) : color;
}

static void segment_fill(toolkit_canvas_t *canvas, const segment_t *segment, const toolkit_rectangle_t *area, int erased) {
    const setup_partition_t *partition = segment->partition;
    if (partition && is_ocarina(partition)) {
        toolkit_gradient_stop_t stops[] = { { 0, OCARINA_START }, { 1, TOOLKIT_COLOR_ACCENT } };
        toolkit_gradient_t gradient = { *area, 0, 0, 0.5f, 1, 0.5f, 0, 0, stops, 2 };
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, SEGMENT_RADIUS, 0, &gradient, 0, 0 });
        return;
    }
    toolkit_color_t color = !partition ? UNALLOCATED_COLOR : partition->kind == SETUP_PARTITION_ESP ? ESP_COLOR
                          : partition->kind == SETUP_PARTITION_MICROSOFT_RESERVED ? RESERVED_COLOR : partition->kind == SETUP_PARTITION_RECOVERY ? RECOVERY_COLOR : FREE_PART_COLOR;
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, SEGMENT_RADIUS, faded(color, erased), NULL, 0, 0 });
    int shows_use = partition && partition->kind == SETUP_PARTITION_DATA && partition->action == SETUP_PARTITION_KEEP && partition->size;
    if (!shows_use) return;
    float used = area->width * (float)(partition->used < partition->size ? partition->used : partition->size) / (float)partition->size;
    if (used < 2 * SEGMENT_RADIUS) return;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x, area->y, used, area->height }, SEGMENT_RADIUS, faded(USED_COLOR, erased), NULL, 0, 0 });
    if (used < area->width - SEGMENT_RADIUS)   /* a straight edge where the used space ends */
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + used - SEGMENT_RADIUS, area->y, SEGMENT_RADIUS, area->height }, 0, faded(USED_COLOR, erased), NULL, 0, 0 });
}

/* The title and detail lines when they fit the segment; a narrow segment shows the title alone, a tiny one nothing. */
static void segment_label(toolkit_canvas_t *canvas, const segment_t *segment, const toolkit_rectangle_t *area, int erased) {
    char title[TEXT_CAPACITY], detail[TEXT_CAPACITY];
    segment_texts(segment, title, detail);
    int ocarina = segment->partition && is_ocarina(segment->partition);
    toolkit_color_t color = faded(ocarina ? TOOLKIT_COLOR_TEXT_ON_ACCENT : TOOLKIT_COLOR_TEXT_PRIMARY, erased);
    toolkit_text_t first = { title, area->x + SEGMENT_PADDING_X, 0, TITLE_SIZE, ocarina ? TOOLKIT_WEIGHT_SEMIBOLD : TOOLKIT_WEIGHT_REGULAR, color, 0 };
    toolkit_text_t second = { detail, first.x, 0, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, faded(ocarina ? OCARINA_DETAIL_COLOR : DETAIL_COLOR, erased), 0 };
    float room = area->width - 2 * SEGMENT_PADDING_X;
    if (segment->partition && segment->partition->kind == SETUP_PARTITION_ESP && toolkit_text_width(canvas, &first) > room) first.text = "EFI";
    if (!title[0] || toolkit_text_width(canvas, &first) > room) return;
    int both = detail[0] && toolkit_text_width(canvas, &second) <= room;
    float first_height = toolkit_text_line_height(canvas, TITLE_SIZE), second_height = both ? toolkit_text_line_height(canvas, DETAIL_SIZE) : 0;
    first.y = area->y + (area->height - first_height - second_height) / 2;
    second.y = first.y + first_height;
    toolkit_draw_text(canvas, &first);
    if (both) toolkit_draw_text(canvas, &second);
    if (!erased) return;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { first.x, first.y + first_height / 2, toolkit_text_width(canvas, &first), STRIKE_HEIGHT }, 0, color, NULL, 0, 0 });
    if (both) toolkit_draw_box(canvas, &(toolkit_box_t){ { second.x, second.y + second_height / 2, toolkit_text_width(canvas, &second), STRIKE_HEIGHT }, 0, color, NULL, 0, 0 });
}

int setup_partition_bar_draw(toolkit_canvas_t *canvas, const setup_partition_bar_t *bar, setup_bar_segment_t *placed) {
    segment_t segments[SETUP_BAR_SEGMENT_LIMIT];
    float widths[SETUP_BAR_SEGMENT_LIMIT];
    int count = segments_collect(bar, segments);
    widths_compute(segments, count, bar->area.width, widths);
    float x = bar->area.x;
    for (int index = 0; index < count; index++) {
        toolkit_rectangle_t area = { x, bar->area.y, widths[index], bar->area.height };
        segment_fill(canvas, &segments[index], &area, bar->erased);
        segment_label(canvas, &segments[index], &area, bar->erased);
        if (segments[index].partition && segments[index].partition == bar->selected)
            toolkit_draw_box(canvas, &(toolkit_box_t){ area, SEGMENT_RADIUS, 0, NULL, TOOLKIT_COLOR_ACCENT, SELECTED_STROKE });
        if (placed) placed[index] = (setup_bar_segment_t){ area, segments[index].partition, segments[index].start, segments[index].size };
        x += widths[index] + SEGMENT_GAP;
    }
    return count;
}
