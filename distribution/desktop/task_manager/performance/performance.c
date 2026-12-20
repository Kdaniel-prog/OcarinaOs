/* distribution/desktop/task_manager/performance/performance.c — the Performance page of docs/design/task-manager-performance-mockup.png (docs/desktop/task-manager.md#performance). */
#include "task_manager/task_manager.h"
#include <stdio.h>
#include <time.h>

#define BODY_PADDING_LEFT   16.0f          /* .performance-body */
#define BODY_GAP            16.0f
#define DEVICE_LIST_WIDTH   300.0f         /* .device-list */
#define TILE_HEIGHT         86.0f          /* .device-tile */
#define TILE_GAP            4.0f
#define TILE_PADDING        12.0f
#define TILE_GRAPH_WIDTH    96.0f
#define TILE_GRAPH_HEIGHT   56.0f
#define TILE_RADIUS         6.0f
#define DETAIL_TITLE_SIZE   28.0f          /* .device-detail-header */
#define DETAIL_NAME_SIZE    16.0f
#define CAPTION_SIZE        12.0f          /* .graph-caption */
#define CORE_COLUMNS        4              /* .core-grid */
#define CORE_GAP            8.0f
#define CORE_HEIGHT         172.0f         /* .core-graph */
#define STATISTIC_VALUE     22.0f          /* .statistic b */
#define STATISTIC_GAP_X     40.0f
#define STATISTIC_GAP_Y     14.0f
#define TABLE_TEXT_SIZE     13.0f          /* .statistic-table */
#define TABLE_ROW_HEIGHT    20.0f
#define TABLE_COLUMN_GAP    24.0f
#define CPU_COLOR           0xFF4CC2FFu
#define MEMORY_COLOR        0xFFB48CFFu
#define CORE_BORDER         0x804CC2FFu
#define GIGABYTE            (1024.0 * 1024.0 * 1024.0)

typedef struct {
    const char *label, *value;
} fact_t;

static void graph_draw(toolkit_canvas_t *canvas, const sampling_history_t *history, const toolkit_rectangle_t *area, toolkit_color_t color) {
    float values[SAMPLING_HISTORY_LENGTH];
    int count = sampling_history_values(history, values);
    toolkit_draw_graph(canvas, &(toolkit_graph_t){ *area, values, count, SAMPLING_HISTORY_LENGTH, color });
}

static void caption_draw(toolkit_canvas_t *canvas, const char *left, const char *right, const toolkit_rectangle_t *row) {
    toolkit_draw_text(canvas, &(toolkit_text_t){ left, row->x, row->y, CAPTION_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
    toolkit_text_t text = { right, 0, row->y, CAPTION_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    text.x = row->x + row->width - toolkit_text_width(canvas, &text);
    toolkit_draw_text(canvas, &text);
}

static void memory_amounts(const sampling_t *sampling, char *text, int capacity) {
    double used = (double)(sampling->memory_total - sampling->memory_available) / GIGABYTE, total = (double)sampling->memory_total / GIGABYTE;
    double percent = sampling->memory_total ? 100.0 * used / total : 0;
    snprintf(text, (size_t)capacity, "%.1f / %.1f GB (%.0f%%)", used, total, percent);
}

/* ── The device list ───────────────────────────────────────────────────── */

static void tile_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, device_t device, const toolkit_rectangle_t *area) {
    const sampling_t *sampling = &task_manager->sampling;
    char detail[64], spoken[96];
    if (device == DEVICE_CPU) snprintf(detail, sizeof(detail), "%.0f%%", sampling->all.percent);
    else memory_amounts(sampling, detail, sizeof(detail));
    const char *title = device == DEVICE_CPU ? "CPU" : "Memory";
    snprintf(spoken, sizeof(spoken), "%s, %s", title, detail);
    int chosen = task_manager->device == device;
    toolkit_next(canvas, &(toolkit_next_t){ spoken, 0, TOOLKIT_ROLE_LIST_ITEM });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE | (chosen ? TOOLKIT_REGION_CHECKED : 0), NULL, 1 });
    if (chosen || (state & TOOLKIT_HOVERED))
        toolkit_draw_box(canvas, &(toolkit_box_t){ *area, TILE_RADIUS, TOOLKIT_COLOR_CARD_HOVER, NULL, chosen ? TOOLKIT_COLOR_STROKE_SUBTLE : 0, 1 });
    toolkit_color_t color = device == DEVICE_CPU ? CPU_COLOR : MEMORY_COLOR;
    toolkit_rectangle_t graph = { area->x + TILE_PADDING, area->y + (area->height - TILE_GRAPH_HEIGHT) / 2, TILE_GRAPH_WIDTH, TILE_GRAPH_HEIGHT };
    graph_draw(canvas, device == DEVICE_CPU ? &sampling->all.history : &sampling->memory_history, &graph, color);
    toolkit_draw_box(canvas, &(toolkit_box_t){ graph, 2, 0, NULL, color, 1 });
    float text_x = graph.x + TILE_GRAPH_WIDTH + 14, width = area->x + area->width - TILE_PADDING - text_x;
    float title_height = toolkit_text_line_height(canvas, TEXT_SIZE), text_y = area->y + (area->height - title_height - 2 - toolkit_text_line_height(canvas, DETAIL_SIZE)) / 2;
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ title, text_x, text_y, TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, width });
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ detail, text_x, text_y + title_height + 2, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, width });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, TILE_RADIUS);
    if (state & TOOLKIT_ACTIVATED) task_manager->device = device;
}

/* ── The device's details ──────────────────────────────────────────────── */

/* Returns the y below the header. */
static float detail_header_draw(toolkit_canvas_t *canvas, const char *title, const char *name, const toolkit_rectangle_t *area) {
    float y = area->y + 4, title_height = toolkit_text_line_height(canvas, DETAIL_TITLE_SIZE);
    toolkit_text_t heading = { title, area->x, y, DETAIL_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_draw_text(canvas, &heading);
    float room = area->width - toolkit_text_width(canvas, &heading) - 24;
    toolkit_text_t detail = { name, 0, y + title_height - toolkit_text_line_height(canvas, DETAIL_NAME_SIZE) - 2, DETAIL_NAME_SIZE, TOOLKIT_WEIGHT_REGULAR,
                              TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float width = toolkit_text_width(canvas, &detail);
    detail.x = area->x + area->width - (width < room ? width : room);
    detail.maximum_width = room;
    if (room > 0) toolkit_draw_text_fitted(canvas, &detail);
    return y + title_height + 12;
}

/* The statistics under the graph: big values in rows of four, the fixed facts in a table on the right. */
static void statistics_draw(toolkit_canvas_t *canvas, const fact_t *facts, int count, const fact_t *table, const toolkit_rectangle_t *area) {
    float x = area->x, y = area->y, label_height = toolkit_text_line_height(canvas, DETAIL_SIZE), value_height = toolkit_text_line_height(canvas, STATISTIC_VALUE);
    float table_label_width = 0, table_value_width = 0;
    for (int row = 0; table[row].label; row++) {
        toolkit_text_t label = { table[row].label, 0, 0, TABLE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, 0, 0 }, value = { table[row].value, 0, 0, TABLE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, 0, 0 };
        float label_width = toolkit_text_width(canvas, &label), value_width = toolkit_text_width(canvas, &value);
        table_label_width = label_width > table_label_width ? label_width : table_label_width;
        table_value_width = value_width > table_value_width ? value_width : table_value_width;
    }
    float table_x = area->x + area->width - table_label_width - TABLE_COLUMN_GAP - table_value_width;
    for (int index = 0; index < count; index++) {
        toolkit_text_t value = { facts[index].value, x, y + label_height, STATISTIC_VALUE, TOOLKIT_WEIGHT_MEDIUM, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
        toolkit_text_t label = { facts[index].label, 0, 0, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, 0, 0 };
        float width = toolkit_text_width(canvas, &value), label_width = toolkit_text_width(canvas, &label);
        width = label_width > width ? label_width : width;
        if (x > area->x && x + width > table_x - STATISTIC_GAP_X) { x = area->x; y += label_height + value_height + STATISTIC_GAP_Y; value.x = x; value.y = y + label_height; }
        toolkit_draw_text(canvas, &(toolkit_text_t){ facts[index].label, x, y, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
        toolkit_draw_text(canvas, &value);
        x += width + STATISTIC_GAP_X;
    }
    for (int row = 0; table[row].label && table_x > area->x; row++) {
        float row_y = area->y + (float)row * TABLE_ROW_HEIGHT;
        toolkit_draw_text(canvas, &(toolkit_text_t){ table[row].label, table_x, row_y, TABLE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
        toolkit_draw_text(canvas, &(toolkit_text_t){ table[row].value, table_x + table_label_width + TABLE_COLUMN_GAP, row_y, TABLE_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                                                     TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    }
}

static void up_time_text(char *text, int capacity) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long seconds = (long)now.tv_sec;
    snprintf(text, (size_t)capacity, "%ld:%02ld:%02ld:%02ld", seconds / 86400, seconds / 3600 % 24, seconds / 60 % 60, seconds % 60);
}

/* One graph per processor, four to a row, at most SAMPLING_PROCESSOR_LIMIT. */
static float cores_draw(toolkit_canvas_t *canvas, const sampling_t *sampling, const toolkit_rectangle_t *area) {
    int shown = sampling->processor_count < SAMPLING_PROCESSOR_LIMIT ? sampling->processor_count : SAMPLING_PROCESSOR_LIMIT;
    int columns = shown < CORE_COLUMNS ? shown : CORE_COLUMNS, rows = (shown + columns - 1) / columns;
    float width = (area->width - (float)(columns - 1) * CORE_GAP) / (float)columns;
    float height = (area->height - (float)(rows - 1) * CORE_GAP) / (float)rows;
    height = height > CORE_HEIGHT ? CORE_HEIGHT : height;
    for (int core = 0; core < shown; core++) {
        toolkit_rectangle_t graph = { area->x + (float)(core % columns) * (width + CORE_GAP), area->y + (float)(core / columns) * (height + CORE_GAP), width, height };
        graph_draw(canvas, &sampling->processors[core].history, &graph, CPU_COLOR);
        toolkit_draw_box(canvas, &(toolkit_box_t){ graph, 2, 0, NULL, CORE_BORDER, 1 });
        char label[16];
        snprintf(label, sizeof(label), "CPU %d", core);
        toolkit_draw_text(canvas, &(toolkit_text_t){ label, graph.x + 8, graph.y + 6, CAPTION_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY, 0 });
    }
    return area->y + (float)rows * (height + CORE_GAP) - CORE_GAP;
}

static void cpu_detail_draw(toolkit_canvas_t *canvas, const sampling_t *sampling, const toolkit_rectangle_t *area) {
    float y = detail_header_draw(canvas, "CPU", sampling->processor_name, area);
    float caption_height = toolkit_text_line_height(canvas, CAPTION_SIZE), statistics_height = 130;
    caption_draw(canvas, "% utilization per logical processor over 60 seconds", "100%", &(toolkit_rectangle_t){ area->x, y, area->width, 0 });
    y += caption_height + 6;
    y = cores_draw(canvas, sampling, &(toolkit_rectangle_t){ area->x, y, area->width, area->y + area->height - y - caption_height - 20 - statistics_height });
    caption_draw(canvas, "60 seconds", "0", &(toolkit_rectangle_t){ area->x, y + 6, area->width, 0 });
    char utilization[16], processes[16], threads[16], up_time[32], logical[32];
    snprintf(utilization, sizeof(utilization), "%.0f%%", sampling->all.percent);
    snprintf(processes, sizeof(processes), "%d", sampling->count);
    snprintf(threads, sizeof(threads), "%d", sampling->thread_count);
    up_time_text(up_time, sizeof(up_time));
    if (sampling->processor_count > SAMPLING_PROCESSOR_LIMIT) snprintf(logical, sizeof(logical), "%d (%d shown)", sampling->processor_count, SAMPLING_PROCESSOR_LIMIT);
    else snprintf(logical, sizeof(logical), "%d", sampling->processor_count);
    const fact_t facts[] = { { "Utilization", utilization }, { "Processes", processes }, { "Threads", threads }, { "Up time", up_time } };
    const fact_t table[] = { { "Logical processors", logical }, { "Scheduler", "EEVDF, all CPUs" }, { "Idle state", "hlt, tickless" }, { NULL, NULL } };
    statistics_draw(canvas, facts, 4, table, &(toolkit_rectangle_t){ area->x, y + caption_height + 20, area->width, statistics_height });
}

static void memory_detail_draw(toolkit_canvas_t *canvas, const sampling_t *sampling, const toolkit_rectangle_t *area) {
    char total[32], in_use[32], available[32], cached[32], percent[16];
    size_text(sampling->memory_total, total, sizeof(total));
    size_text(sampling->memory_total - sampling->memory_available, in_use, sizeof(in_use));
    size_text(sampling->memory_available, available, sizeof(available));
    size_text(sampling->memory_cached, cached, sizeof(cached));
    snprintf(percent, sizeof(percent), "%.0f%%", sampling->memory_total ? 100.0 * (double)(sampling->memory_total - sampling->memory_available) / (double)sampling->memory_total : 0.0);
    float y = detail_header_draw(canvas, "Memory", total, area);
    float caption_height = toolkit_text_line_height(canvas, CAPTION_SIZE), statistics_height = 130;
    caption_draw(canvas, "Memory usage over 60 seconds", total, &(toolkit_rectangle_t){ area->x, y, area->width, 0 });
    y += caption_height + 6;
    float height = area->y + area->height - y - caption_height - 20 - statistics_height, limit = 2 * CORE_HEIGHT + CORE_GAP;
    toolkit_rectangle_t graph = { area->x, y, area->width, height > limit ? limit : height };
    graph_draw(canvas, &sampling->memory_history, &graph, MEMORY_COLOR);
    toolkit_draw_box(canvas, &(toolkit_box_t){ graph, 2, 0, NULL, (MEMORY_COLOR & 0x00FFFFFFu) | 0x80000000u, 1 });
    y += graph.height;
    caption_draw(canvas, "60 seconds", "0", &(toolkit_rectangle_t){ area->x, y + 6, area->width, 0 });
    const fact_t facts[] = { { "In use", in_use }, { "Available", available }, { "Cached", cached } };
    const fact_t table[] = { { "Total", total }, { "In use", percent }, { NULL, NULL } };
    statistics_draw(canvas, facts, 3, table, &(toolkit_rectangle_t){ area->x, y + caption_height + 20, area->width, statistics_height });
}

void performance_page_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const toolkit_rectangle_t *area) {
    toolkit_draw_text(canvas, &(toolkit_text_t){ "Performance", area->x + PAGE_PADDING_LEFT, area->y + (PAGE_HEADER_HEIGHT - toolkit_text_line_height(canvas, PAGE_TITLE_SIZE)) / 2,
                                                 PAGE_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
    command_t command = { area->x + area->width - PAGE_PADDING_RIGHT, area->y + PAGE_HEADER_HEIGHT / 2, "ic_fluent_window_new_20_regular", "Run new task", 0, 0 };
    if (command_draw(canvas, &command)) run_task_open(task_manager);
    float top = area->y + PAGE_HEADER_HEIGHT, bottom = area->y + area->height - 16, x = area->x + BODY_PADDING_LEFT;
    for (int device = 0; device < DEVICE_COUNT; device++)
        tile_draw(canvas, task_manager, (device_t)device, &(toolkit_rectangle_t){ x, top + (float)device * (TILE_HEIGHT + TILE_GAP), DEVICE_LIST_WIDTH, TILE_HEIGHT });
    toolkit_rectangle_t detail = { x + DEVICE_LIST_WIDTH + BODY_GAP, top, area->x + area->width - PAGE_PADDING_RIGHT - x - DEVICE_LIST_WIDTH - BODY_GAP, bottom - top };
    if (detail.width < 200) return;
    if (task_manager->device == DEVICE_CPU) cpu_detail_draw(canvas, &task_manager->sampling, &detail);
    else memory_detail_draw(canvas, &task_manager->sampling, &detail);
}
