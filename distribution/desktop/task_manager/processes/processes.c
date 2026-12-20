/* distribution/desktop/task_manager/processes/processes.c — the Processes page of docs/design/task-manager-mockup.png (docs/desktop/task-manager.md#processes). */
#include "task_manager/task_manager.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define COLUMNS_HEIGHT     56.0f           /* .process-table th: the total over the column's name */
#define ROW_HEIGHT         40.0f           /* .process-table td */
#define GROUP_HEIGHT       44.0f           /* .process-table tr.group td */
#define ROW_ICON_SIZE      24.0f
#define CELL_PADDING       14.0f
#define NAME_GAP           12.0f
#define RUNS_AS_WIDTH      156.0f
#define NUMBER_WIDTH       160.0f
#define TOTAL_SIZE         17.0f
#define PILL_TEXT_SIZE     12.0f
#define PILL_HEIGHT        20.0f
#define PILL_PADDING       8.0f
#define PILL_DOT_SIZE      5.0f
#define SORT_ICON_SIZE     16.0f
#define HOVER_FILL         0x0AFFFFFFu
#define EFFICIENCY_COLOR   0xFF7EE787u     /* .efficiency-leaf */
#define ERROR_COLOR        0xFFFF99A4u
#define EFFICIENT_NICE     19              /* the lowest priority: Windows' efficiency mode */
#define FIRST_PID          1               /* init: ending it would end the whole system */

/* .process-table td.load-1 to load-4: warmer cells for busier processes. */
static const toolkit_color_t load_colors[] = { 0x0AFFAA3Cu, 0x1FFFAA3Cu, 0x38FFAA3Cu, 0x5CFF8C3Cu };

typedef struct {
    const char     *label;
    toolkit_color_t fill, text;
} personality_style_t;

/* .personality.linux, .windows and .native */
static const personality_style_t personality_styles[] = {
    [RUNS_AS_LINUX] = { "Linux", 0x24FFC400u, 0xFFFFD666u },
    [RUNS_AS_WINDOWS] = { "Windows", 0x244CC2FFu, 0xFF7FD4FFu },
    [RUNS_AS_NATIVE] = { "Native", 0x29A078FFu, 0xFFC3A8FFu },
};

static const char *row_name(const process_row_t *row) {
    return row->application ? row->application->name : row->sample->program;
}

/* A .exe runs through the Windows layer; our own programs and the kernel's threads are native; the rest is Linux. */
static runs_as_t runs_as_of(const process_sample_t *sample) {
    size_t length = strlen(sample->program);
    if (length > 4 && strcasecmp(sample->program + length - 4, ".exe") == 0) return RUNS_AS_WINDOWS;
    if (sample->kernel_thread || strncmp(sample->program, "ocarina-", 8) == 0 || sample->pid == FIRST_PID) return RUNS_AS_NATIVE;
    return RUNS_AS_LINUX;
}

static process_sort_t current_sort;
static int current_descending;

/* Programs with a desktop entry come first; within each group the chosen column decides, then the name, then the pid. */
static int row_compare(const void *left, const void *right) {
    const process_row_t *first = left, *second = right;
    if (!first->application != !second->application) return first->application ? -1 : 1;
    int order;
    if (current_sort == SORT_RUNS_AS) order = (int)first->runs_as - (int)second->runs_as;
    else if (current_sort == SORT_CPU) order = (first->sample->cpu_percent > second->sample->cpu_percent) - (first->sample->cpu_percent < second->sample->cpu_percent);
    else if (current_sort == SORT_MEMORY)
        order = (first->sample->resident_bytes > second->sample->resident_bytes) - (first->sample->resident_bytes < second->sample->resident_bytes);
    else order = strcasecmp(row_name(first), row_name(second));
    if (current_descending) order = -order;
    if (order == 0) order = strcasecmp(row_name(first), row_name(second));
    if (order == 0) order = (first->sample->pid > second->sample->pid) - (first->sample->pid < second->sample->pid);
    return order;
}

static int row_matches(const process_row_t *row, const char *search) {
    if (!search[0]) return 1;
    char pid[16];
    snprintf(pid, sizeof(pid), "%d", row->sample->pid);
    return strcasestr(row_name(row), search) || strcasestr(row->sample->program, search) || strcmp(pid, search) == 0;
}

void processes_rebuild(task_manager_t *task_manager) {
    sampling_t *sampling = &task_manager->sampling;
    if (sampling->count > task_manager->row_capacity) {
        process_row_t *rows = realloc(task_manager->rows, (size_t)sampling->count * sizeof(*rows));
        if (!rows) return;
        task_manager->rows = rows;
        task_manager->row_capacity = sampling->count;
    }
    task_manager->row_count = task_manager->app_count = 0;
    for (int index = 0; index < sampling->count; index++) {
        const process_sample_t *sample = &sampling->processes[index];
        process_row_t row = { sample, applications_find(&task_manager->applications, sample->program), runs_as_of(sample) };
        if (!row_matches(&row, task_manager->search)) continue;
        task_manager->rows[task_manager->row_count++] = row;
        task_manager->app_count += row.application != NULL;
    }
    current_sort = task_manager->sort;
    current_descending = task_manager->descending;
    qsort(task_manager->rows, (size_t)task_manager->row_count, sizeof(process_row_t), row_compare);
    task_manager->selected_row = -1;
    for (int index = 0; index < task_manager->row_count; index++)
        if (task_manager->rows[index].sample->pid == task_manager->selected_pid) task_manager->selected_row = index;
}

static void selection_set(task_manager_t *task_manager, int index) {
    task_manager->selected_row = index;
    task_manager->selected_pid = task_manager->rows[index].sample->pid;
}

static const process_row_t *selected(const task_manager_t *task_manager) {
    return task_manager->selected_row >= 0 ? &task_manager->rows[task_manager->selected_row] : NULL;
}

/* ── End task, efficiency mode and the row menu ────────────────────────── */

static int can_end(const process_row_t *row) {
    return row && row->sample->pid != FIRST_PID && !row->sample->kernel_thread;
}

static void status_set(task_manager_t *task_manager, const char *verb, const process_row_t *row, int result) {
    if (result == 0) snprintf(task_manager->status, sizeof(task_manager->status), "%s %s", verb, row_name(row));
    else snprintf(task_manager->status, sizeof(task_manager->status), "Could not change %s: %s", row_name(row), strerror(errno));
    toolkit_speak_focus_name(task_manager->window, task_manager->status);
}

static void end_task(task_manager_t *task_manager) {
    const process_row_t *row = selected(task_manager);
    if (can_end(row)) status_set(task_manager, "Asked to close:", row, kill(row->sample->pid, SIGTERM));
}

/* The lowest priority, like Windows' efficiency mode; again to give the normal one back. */
static void efficiency_toggle(task_manager_t *task_manager) {
    const process_row_t *row = selected(task_manager);
    if (!can_end(row)) return;
    int efficient = row->sample->nice >= EFFICIENT_NICE;
    status_set(task_manager, efficient ? "Efficiency mode off:" : "Efficiency mode on:", row,
               setpriority(PRIO_PROCESS, (id_t)row->sample->pid, efficient ? 0 : EFFICIENT_NICE));
}

/* The program's file, from /proc/<pid>/exe; 0, or -1 for a process without one. */
static int program_path(int pid, char *path, size_t capacity) {
    char link[48];
    snprintf(link, sizeof(link), "/proc/%d/exe", pid);
    ssize_t length = readlink(link, path, capacity - 1);
    if (length <= 0) return -1;
    path[length] = 0;
    return 0;
}

static void row_menu_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager) {
    const process_row_t *row = selected(task_manager);
    if (!row) { task_manager->menu.open = 0; return; }
    char path[512];
    int has_path = program_path(row->sample->pid, path, sizeof(path)) == 0, efficient = row->sample->nice >= EFFICIENT_NICE;
    const toolkit_menu_item_t items[] = {
        { "ic_fluent_dismiss_circle_20_regular", "End task", "Del", 0, !can_end(row) },
        { "ic_fluent_leaf_one_20_regular", efficient ? "Turn off efficiency mode" : "Efficiency mode", NULL, 0, !can_end(row) },
        { "ic_fluent_folder_open_20_regular", "Open file location", NULL, 1, !has_path },
    };
    int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &task_manager->menu, items, 3 });
    if (chosen == 0) end_task(task_manager);
    else if (chosen == 1) efficiency_toggle(task_manager);
    else if (chosen == 2) applications_launch_id(&task_manager->applications, "ocarina-files", path);
}

/* ── The table ─────────────────────────────────────────────────────────── */

typedef struct {
    float name_x, runs_as_x, cpu_x, memory_x, right;   /* each column's left edge; numbers are right-aligned in theirs */
} columns_t;

static columns_t columns_compute(const toolkit_rectangle_t *area) {
    float right = area->x + area->width;
    return (columns_t){ area->x, right - 2 * NUMBER_WIDTH - RUNS_AS_WIDTH, right - 2 * NUMBER_WIDTH, right - NUMBER_WIDTH, right };
}

static float text_right(toolkit_canvas_t *canvas, const toolkit_text_t *text, float right) {
    toolkit_text_t placed = *text;
    placed.x = right - toolkit_text_width(canvas, &placed);
    toolkit_draw_text(canvas, &placed);
    return placed.x;
}

static float memory_percent(const sampling_t *sampling) {
    return sampling->memory_total ? 100.0f * (float)(sampling->memory_total - sampling->memory_available) / (float)sampling->memory_total : 0;
}

/* A column heading: the machine's total over the column's name ("31%" over "CPU"); a click sorts by it. */
static void heading_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const toolkit_rectangle_t *area, process_sort_t sort) {
    static const char *const names[SORT_COUNT] = { "Name", "Runs as", "CPU", "Memory" };
    char total[16] = "", spoken[64];
    if (sort == SORT_CPU) snprintf(total, sizeof(total), "%.0f%%", task_manager->sampling.all.percent);
    else if (sort == SORT_MEMORY) snprintf(total, sizeof(total), "%.0f%%", memory_percent(&task_manager->sampling));
    int sorted = task_manager->sort == sort, numeric = sort == SORT_CPU || sort == SORT_MEMORY;
    snprintf(spoken, sizeof(spoken), "Sort by %s%s%s", names[sort], total[0] ? ", " : "", total);
    toolkit_next(canvas, &(toolkit_next_t){ spoken, 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    if (state & TOOLKIT_HOVERED) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, CONTROL_RADIUS, HOVER_FILL, NULL, 0, 0 });
    float label_y = area->y + area->height - 8 - toolkit_text_line_height(canvas, DETAIL_SIZE);
    toolkit_text_t label = { names[sort], area->x + CELL_PADDING, label_y, DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR,
                             sorted ? TOOLKIT_COLOR_TEXT_PRIMARY : TOOLKIT_COLOR_TEXT_SECONDARY, 0 };
    float icon_room = sorted ? SORT_ICON_SIZE + 4 : 0, right = area->x + area->width - CELL_PADDING;
    if (numeric) {
        if (total[0]) text_right(canvas, &(toolkit_text_t){ total, 0, label_y - toolkit_text_line_height(canvas, TOTAL_SIZE), TOTAL_SIZE, TOOLKIT_WEIGHT_SEMIBOLD,
                                                            TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, right);
        label.x = right - icon_room - toolkit_text_width(canvas, &label);
    }
    toolkit_draw_text(canvas, &label);
    if (sorted)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ task_manager->descending ? "ic_fluent_chevron_down_16_regular" : "ic_fluent_chevron_up_16_regular",
                                                     { label.x + toolkit_text_width(canvas, &label) + 4, label_y, SORT_ICON_SIZE, SORT_ICON_SIZE }, label.color });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, CONTROL_RADIUS);
    if (state & TOOLKIT_ACTIVATED) {
        if (sorted) task_manager->descending = !task_manager->descending;
        else { task_manager->sort = sort; task_manager->descending = numeric; }
        processes_rebuild(task_manager);
    }
}

static void headings_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const columns_t *columns, float y) {
    heading_draw(canvas, task_manager, &(toolkit_rectangle_t){ columns->name_x, y, columns->runs_as_x - columns->name_x, COLUMNS_HEIGHT }, SORT_NAME);
    heading_draw(canvas, task_manager, &(toolkit_rectangle_t){ columns->runs_as_x, y, RUNS_AS_WIDTH, COLUMNS_HEIGHT }, SORT_RUNS_AS);
    heading_draw(canvas, task_manager, &(toolkit_rectangle_t){ columns->cpu_x, y, NUMBER_WIDTH, COLUMNS_HEIGHT }, SORT_CPU);
    heading_draw(canvas, task_manager, &(toolkit_rectangle_t){ columns->memory_x, y, NUMBER_WIDTH, COLUMNS_HEIGHT }, SORT_MEMORY);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { columns->name_x, y + COLUMNS_HEIGHT - 1, columns->right - columns->name_x, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
}

/* load-1 for any work, up to load-4 for a heavy share. */
static toolkit_color_t load_color(float share, const float *steps) {
    int level = 0;
    while (level < 3 && share >= steps[level]) level++;
    return load_colors[level];
}

static void personality_draw(toolkit_canvas_t *canvas, runs_as_t runs_as, float x, float centre) {
    const personality_style_t *style = &personality_styles[runs_as];
    toolkit_text_t label = { style->label, 0, 0, PILL_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, style->text, 0 };
    float width = PILL_PADDING + PILL_DOT_SIZE + 6 + toolkit_text_width(canvas, &label) + PILL_PADDING;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x, centre - PILL_HEIGHT / 2, width, PILL_HEIGHT }, PILL_HEIGHT / 2, style->fill, NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { x + PILL_PADDING, centre - PILL_DOT_SIZE / 2, PILL_DOT_SIZE, PILL_DOT_SIZE }, PILL_DOT_SIZE / 2, style->text, NULL, 0, 0 });
    label.x = x + PILL_PADDING + PILL_DOT_SIZE + 6;
    label.y = centre - toolkit_text_line_height(canvas, PILL_TEXT_SIZE) / 2;
    toolkit_draw_text(canvas, &label);
}

static void row_cells_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const process_row_t *row, const columns_t *columns, float y) {
    static const float cpu_steps[] = { 5, 10, 25 }, memory_steps[] = { 2, 5, 10 };
    float memory_share = task_manager->sampling.memory_total ? 100.0f * (float)row->sample->resident_bytes / (float)task_manager->sampling.memory_total : 0;
    toolkit_draw_box(canvas, &(toolkit_box_t){ { columns->cpu_x, y, NUMBER_WIDTH, ROW_HEIGHT }, 0, load_color(row->sample->cpu_percent, cpu_steps), NULL, 0, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ { columns->memory_x, y, NUMBER_WIDTH, ROW_HEIGHT }, 0, load_color(memory_share, memory_steps), NULL, 0, 0 });
    float centre = y + ROW_HEIGHT / 2, text_y = centre - toolkit_text_line_height(canvas, TEXT_SIZE) / 2;
    application_icon_draw(canvas, row->application, &(toolkit_rectangle_t){ columns->name_x + CELL_PADDING, centre - ROW_ICON_SIZE / 2, ROW_ICON_SIZE, ROW_ICON_SIZE });
    float name_x = columns->name_x + CELL_PADDING + ROW_ICON_SIZE + NAME_GAP, name_room = columns->runs_as_x - name_x - CELL_PADDING;
    toolkit_text_t name = { row_name(row), name_x, text_y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float name_width = toolkit_text_width(canvas, &name);
    name.maximum_width = name_room;
    toolkit_draw_text_fitted(canvas, &name);
    if (row->sample->nice >= EFFICIENT_NICE && name_width + 140 < name_room)
        toolkit_draw_text(canvas, &(toolkit_text_t){ "· Efficiency mode", name_x + name_width + 8, centre - toolkit_text_line_height(canvas, DETAIL_SIZE) / 2, DETAIL_SIZE,
                                                     TOOLKIT_WEIGHT_REGULAR, EFFICIENCY_COLOR, 0 });
    personality_draw(canvas, row->runs_as, columns->runs_as_x + CELL_PADDING, centre);
    char text[32];
    snprintf(text, sizeof(text), "%.1f%%", row->sample->cpu_percent);
    text_right(canvas, &(toolkit_text_t){ text, 0, text_y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, columns->memory_x - CELL_PADDING);
    size_text(row->sample->resident_bytes, text, sizeof(text));
    text_right(canvas, &(toolkit_text_t){ text, 0, text_y, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, 0 }, columns->right - CELL_PADDING);
}

static void row_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, int index, const columns_t *columns, float y) {
    const process_row_t *row = &task_manager->rows[index];
    toolkit_rectangle_t area = { columns->name_x, y, columns->right - columns->name_x, ROW_HEIGHT };
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ area, 0, NULL, 0 });
    int chosen = index == task_manager->selected_row;
    row_cells_draw(canvas, task_manager, row, columns, y);
    if (chosen || (state & TOOLKIT_HOVERED)) toolkit_draw_box(canvas, &(toolkit_box_t){ area, CONTROL_RADIUS, chosen ? TOOLKIT_COLOR_ACCENT_TINT : HOVER_FILL, NULL, 0, 0 });
    if (state & (TOOLKIT_ACTIVATED | TOOLKIT_SECONDARY)) {
        selection_set(task_manager, index);
        task_manager->focus_list = 1;
    }
    if (state & TOOLKIT_SECONDARY) {
        float x, pointer_y;
        toolkit_pointer_position(canvas, &x, &pointer_y);
        toolkit_menu_open(&task_manager->menu, x >= 0 ? x : area.x + CELL_PADDING, x >= 0 ? pointer_y : y + ROW_HEIGHT);
    }
}

static void group_draw(toolkit_canvas_t *canvas, const char *title, int count, const columns_t *columns, float y) {
    char text[64];
    snprintf(text, sizeof(text), "%s (%d)", title, count);
    toolkit_draw_text(canvas, &(toolkit_text_t){ text, columns->name_x + CELL_PADDING, y + 6 + (GROUP_HEIGHT - 6 - toolkit_text_line_height(canvas, TEXT_SIZE)) / 2,
                                                 TEXT_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 });
}

/* The y of a row in the scrolled list: a group heading sits before the first program and the first background process. */
static float row_offset(const task_manager_t *task_manager, int index) {
    int headings = (task_manager->app_count > 0) + (index >= task_manager->app_count && task_manager->app_count < task_manager->row_count);
    return (float)headings * GROUP_HEIGHT + (float)index * ROW_HEIGHT;
}

static void list_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const columns_t *columns, const toolkit_rectangle_t *area) {
    const process_row_t *chosen = selected(task_manager);
    char spoken[160];
    if (chosen) snprintf(spoken, sizeof(spoken), "Processes, %s selected", row_name(chosen));
    else snprintf(spoken, sizeof(spoken), "Processes, %d running", task_manager->row_count);
    if (task_manager->focus_list) { toolkit_focus_next(canvas); task_manager->focus_list = 0; }
    toolkit_next(canvas, &(toolkit_next_t){ .name = spoken });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, &task_manager->scroll, 0 });
    float content = row_offset(task_manager, task_manager->row_count), limit = content > area->height ? content - area->height : 0;
    task_manager->scroll = task_manager->scroll < 0 ? 0 : task_manager->scroll > limit ? limit : task_manager->scroll;
    task_manager->list_height = area->height;
    if ((state & TOOLKIT_SECONDARY) && chosen) toolkit_menu_open(&task_manager->menu, area->x + area->width / 3, area->y + ROW_HEIGHT);
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, area);
    float top = area->y - task_manager->scroll;
    if (task_manager->app_count) group_draw(canvas, "Apps", task_manager->app_count, columns, top);
    if (task_manager->app_count < task_manager->row_count)
        group_draw(canvas, "Background processes", task_manager->row_count - task_manager->app_count, columns, top + row_offset(task_manager, task_manager->app_count) - GROUP_HEIGHT);
    for (int index = 0; index < task_manager->row_count; index++) {
        float y = top + row_offset(task_manager, index);
        if (y + ROW_HEIGHT < area->y || y > area->y + area->height) continue;
        row_draw(canvas, task_manager, index, columns, y);
    }
    if ((state & TOOLKIT_FOCUSED) && chosen) {
        toolkit_rectangle_t ring = { columns->name_x, top + row_offset(task_manager, task_manager->selected_row), columns->right - columns->name_x, ROW_HEIGHT };
        toolkit_draw_focus_ring(canvas, &ring, CONTROL_RADIUS);
    }
    toolkit_clip_restore(canvas, &saved);
}

static void header_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const toolkit_rectangle_t *area) {
    float title_y = area->y + (PAGE_HEADER_HEIGHT - toolkit_text_line_height(canvas, PAGE_TITLE_SIZE)) / 2;
    toolkit_text_t title = { "Processes", area->x + PAGE_PADDING_LEFT, title_y, PAGE_TITLE_SIZE, TOOLKIT_WEIGHT_SEMIBOLD, TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    toolkit_draw_text(canvas, &title);
    float title_right = title.x + toolkit_text_width(canvas, &title);
    const process_row_t *row = selected(task_manager);
    int efficient = row && row->sample->nice >= EFFICIENT_NICE;
    command_t command = { area->x + area->width - PAGE_PADDING_RIGHT, area->y + PAGE_HEADER_HEIGHT / 2, "ic_fluent_leaf_one_20_regular",
                          efficient ? "Efficiency mode on" : "Efficiency mode", efficient, !can_end(row) };
    if (command_draw(canvas, &command)) efficiency_toggle(task_manager);
    command.icon = "ic_fluent_dismiss_circle_20_regular";
    command.label = "End task";
    command.primary = 1;
    if (command_draw(canvas, &command)) end_task(task_manager);
    command.icon = "ic_fluent_window_new_20_regular";
    command.label = "Run new task";
    command.primary = command.disabled = 0;
    if (command_draw(canvas, &command)) run_task_open(task_manager);
    if (task_manager->status[0] && command.right - title_right > 80) {
        int failed = strncmp(task_manager->status, "Could not", 9) == 0;
        toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ task_manager->status, title_right + 20, area->y + (PAGE_HEADER_HEIGHT - toolkit_text_line_height(canvas, DETAIL_SIZE)) / 2,
                                                             DETAIL_SIZE, TOOLKIT_WEIGHT_REGULAR, failed ? ERROR_COLOR : TOOLKIT_COLOR_TEXT_SECONDARY, command.right - title_right - 40 });
    }
}

void processes_page_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, const toolkit_rectangle_t *area) {
    header_draw(canvas, task_manager, area);
    float y = area->y + PAGE_HEADER_HEIGHT;
    columns_t columns = columns_compute(&(toolkit_rectangle_t){ area->x + 2, y, area->width - 4, 0 });
    headings_draw(canvas, task_manager, &columns, y);
    y += COLUMNS_HEIGHT;
    list_draw(canvas, task_manager, &columns, &(toolkit_rectangle_t){ area->x, y, area->width, area->y + area->height - y });
    if (task_manager->menu.open) row_menu_draw(canvas, task_manager);
}

/* ── Keys ──────────────────────────────────────────────────────────────── */

static void selection_move(task_manager_t *task_manager, int index) {
    if (task_manager->row_count == 0) return;
    index = index < 0 ? 0 : index >= task_manager->row_count ? task_manager->row_count - 1 : index;
    selection_set(task_manager, index);
    const process_row_t *row = &task_manager->rows[index];
    float offset = row_offset(task_manager, index);
    if (offset < task_manager->scroll) task_manager->scroll = offset;
    else if (offset + ROW_HEIGHT > task_manager->scroll + task_manager->list_height) task_manager->scroll = offset + ROW_HEIGHT - task_manager->list_height;
    char spoken[192], memory[32];
    size_text(row->sample->resident_bytes, memory, sizeof(memory));
    snprintf(spoken, sizeof(spoken), "%s, %s, process %d, processor %.0f percent, memory %s", row_name(row), personality_styles[row->runs_as].label,
             row->sample->pid, row->sample->cpu_percent, memory);
    toolkit_speak_focus_name(task_manager->window, spoken);
}

int processes_key(task_manager_t *task_manager, const toolkit_key_t *key) {
    if (toolkit_menu_key(&task_manager->menu, key)) return 1;
    if (key->keysym == XKB_KEY_Escape && task_manager->search[0]) {
        task_manager->search[0] = 0;
        processes_rebuild(task_manager);
        return 1;
    }
    if (toolkit_window_typing(task_manager->window)) return 0;
    int index = task_manager->selected_row;
    switch (key->keysym) {
    case XKB_KEY_Up:     selection_move(task_manager, index < 0 ? 0 : index - 1); return 1;
    case XKB_KEY_Down:   selection_move(task_manager, index + 1); return 1;
    case XKB_KEY_Home:   selection_move(task_manager, 0); return 1;
    case XKB_KEY_End:    selection_move(task_manager, task_manager->row_count - 1); return 1;
    case XKB_KEY_Delete: end_task(task_manager); return 1;
    default: return 0;
    }
}
