/* distribution/desktop/task_manager/main.c — ocarina-task-manager [performance] (docs/desktop/task-manager.md). */
#include "task_manager/task_manager.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define NAVIGATION_WIDTH     236.0f        /* .task-manager-navigation */
#define NAVIGATION_NARROW    60.0f         /* collapsed: the icons alone */
#define NAVIGATION_PADDING_X 8.0f
#define NAVIGATION_PADDING_Y 4.0f
#define ITEM_HEIGHT          44.0f
#define ITEM_ICON_SIZE       22.0f
#define ITEM_GAP             14.0f
#define ITEM_PADDING         12.0f
#define SEARCH_WIDTH         460.0f        /* .task-manager .titlebar .text-field */
#define SEARCH_HEIGHT        34.0f
#define COMMAND_HEIGHT       32.0f         /* .page-header .command */
#define COMMAND_PADDING      12.0f
#define COMMAND_ICON_SIZE    16.0f
#define COMMAND_GAP          8.0f
#define PAGE_FILL            0x08FFFFFFu   /* .task-manager-page */
#define PAGE_RADIUS          8.0f
#define FRAME_FILL           0xFF202020u
#define SAMPLE_SECONDS       1

typedef struct {
    const char *argument, *title, *icon;
} page_entry_t;

static const page_entry_t pages[PAGE_COUNT] = {
    { "processes", "Processes", "ic_fluent_grid_24_regular" },
    { "performance", "Performance", "ic_fluent_pulse_24_regular" },
};

int command_draw(toolkit_canvas_t *canvas, command_t *command) {
    toolkit_text_t label = { command->label, 0, 0, TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR,
                             command->disabled ? TOOLKIT_COLOR_TEXT_TERTIARY : TOOLKIT_COLOR_TEXT_PRIMARY, 0 };
    float width = COMMAND_PADDING + COMMAND_ICON_SIZE + COMMAND_GAP + toolkit_text_width(canvas, &label) + COMMAND_PADDING;
    toolkit_rectangle_t area = { command->right - width, command->y - COMMAND_HEIGHT / 2, width, COMMAND_HEIGHT };
    command->right = area.x - 4;
    toolkit_next(canvas, &(toolkit_next_t){ command->label, 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ area, TOOLKIT_REGION_FOCUSABLE | (command->disabled ? TOOLKIT_REGION_DISABLED : 0), NULL, 0 });
    toolkit_color_t fill = (state & TOOLKIT_PRESSED) ? TOOLKIT_COLOR_CONTROL_PRESSED : (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL_HOVER
                         : command->primary && !command->disabled ? TOOLKIT_COLOR_CARD_HOVER : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ area, CONTROL_RADIUS, fill, NULL, 0, 0 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ command->icon, { area.x + COMMAND_PADDING, command->y - COMMAND_ICON_SIZE / 2, COMMAND_ICON_SIZE, COMMAND_ICON_SIZE }, label.color });
    label.x = area.x + COMMAND_PADDING + COMMAND_ICON_SIZE + COMMAND_GAP;
    label.y = command->y - toolkit_text_line_height(canvas, TEXT_SIZE) / 2;
    toolkit_draw_text(canvas, &label);
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, &area, CONTROL_RADIUS);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

/* One navigation row: the icon, and its title where the row is wide enough; returns 1 when activated. */
static int navigation_item(toolkit_canvas_t *canvas, const page_entry_t *entry, int current, const toolkit_rectangle_t *row) {
    toolkit_next(canvas, &(toolkit_next_t){ entry->title, 0, TOOLKIT_ROLE_LIST_ITEM });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *row, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_color_t fill = current ? TOOLKIT_COLOR_CARD_HOVER : (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *row, CONTROL_RADIUS, fill, NULL, 0, 0 });
    float centre = row->y + ITEM_HEIGHT / 2;
    if (current) toolkit_draw_box(canvas, &(toolkit_box_t){ { row->x, centre - 7, 3, 14 }, 1.5f, TOOLKIT_COLOR_ACCENT, NULL, 0, 0 });
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ entry->icon, { row->x + ITEM_PADDING, centre - ITEM_ICON_SIZE / 2, ITEM_ICON_SIZE, ITEM_ICON_SIZE }, TOOLKIT_COLOR_TEXT_PRIMARY });
    float text_x = row->x + ITEM_PADDING + ITEM_ICON_SIZE + ITEM_GAP;
    if (text_x + ITEM_PADDING < row->x + row->width)
        toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ entry->title, text_x, centre - toolkit_text_line_height(canvas, TEXT_SIZE) / 2, TEXT_SIZE,
                                                             TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_PRIMARY, row->x + row->width - text_x - ITEM_PADDING });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, row, CONTROL_RADIUS);
    return (state & TOOLKIT_ACTIVATED) != 0;
}

static float navigation_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, float top) {
    float width = task_manager->navigation_collapsed ? NAVIGATION_NARROW : NAVIGATION_WIDTH, y = top + NAVIGATION_PADDING_Y;
    toolkit_rectangle_t row = { NAVIGATION_PADDING_X, y, width - 2 * NAVIGATION_PADDING_X, ITEM_HEIGHT };
    const page_entry_t menu = { NULL, task_manager->navigation_collapsed ? "Expand navigation" : "Collapse navigation", "ic_fluent_navigation_20_regular" };
    if (navigation_item(canvas, &menu, 0, &(toolkit_rectangle_t){ row.x, row.y, ITEM_HEIGHT, ITEM_HEIGHT }))
        task_manager->navigation_collapsed = !task_manager->navigation_collapsed;
    for (int index = 0; index < PAGE_COUNT; index++) {
        row.y += ITEM_HEIGHT + 2;
        if (navigation_item(canvas, &pages[index], (int)task_manager->page == index, &row)) task_manager->page = (task_manager_page_t)index;
    }
    return width;
}

/* The search field sits in the middle of the title bar, as in the mockup; typing there shows the matching processes. */
static void search_draw(toolkit_canvas_t *canvas, task_manager_t *task_manager, float title_height) {
    float width = toolkit_canvas_width(canvas), field_width = SEARCH_WIDTH < width - 520 ? SEARCH_WIDTH : width - 520;
    if (field_width < 160) return;
    toolkit_next(canvas, &(toolkit_next_t){ .name = "Type a name or a process number to search" });
    if (toolkit_text_field(canvas, &(toolkit_text_field_t){ { (width - field_width) / 2, (title_height - SEARCH_HEIGHT) / 2, field_width, SEARCH_HEIGHT },
                                                            task_manager->search, sizeof(task_manager->search), "Type a name or PID to search", "ic_fluent_search_20_regular", 0 })) {
        task_manager->page = PAGE_PROCESSES;
        processes_rebuild(task_manager);
    }
}

static void task_manager_draw(toolkit_canvas_t *canvas, void *context) {
    task_manager_t *task_manager = context;
    float width = toolkit_canvas_width(canvas), height = toolkit_canvas_height(canvas);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, 0, width, height }, 0, FRAME_FILL, NULL, 0, 0 });
    float top = toolkit_title_bar(canvas, &(toolkit_title_bar_t){ "Task Manager", "ic_fluent_data_area_32_color" });
    search_draw(canvas, task_manager, top);
    float left = navigation_draw(canvas, task_manager, top);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { left, top, width - left + PAGE_RADIUS, height - top + PAGE_RADIUS }, PAGE_RADIUS, PAGE_FILL, NULL, TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    toolkit_rectangle_t page = { left, top, width - left, height - top };
    toolkit_clip_t saved = toolkit_clip_narrow(canvas, &page);
    if (task_manager->page == PAGE_PROCESSES) processes_page_draw(canvas, task_manager, &page);
    else performance_page_draw(canvas, task_manager, &page);
    toolkit_clip_restore(canvas, &saved);
    run_task_draw(canvas, task_manager);
}

static int task_manager_key(const toolkit_key_t *key, void *context) {
    task_manager_t *task_manager = context;
    if (run_task_key(task_manager, key)) return 1;
    if (task_manager->run_task.open) return 0;
    if (key->control && key->keysym == XKB_KEY_Tab) {
        task_manager->page = (task_manager_page_t)((task_manager->page + 1) % PAGE_COUNT);
        return 1;
    }
    return task_manager->page == PAGE_PROCESSES && processes_key(task_manager, key);
}

static int sample_ready(int descriptor, void *context) {
    task_manager_t *task_manager = context;
    uint64_t expirations;
    if (read(descriptor, &expirations, sizeof(expirations)) < 0) return 0;
    if (sampling_update(&task_manager->sampling) == 0) processes_rebuild(task_manager);
    return 1;
}

/* A one-second timer: the toolkit loop sleeps between samples, so an open Task Manager costs one /proc walk a second. */
static int sampling_start(task_manager_t *task_manager) {
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer < 0) return -1;
    struct itimerspec interval = { { SAMPLE_SECONDS, 0 }, { SAMPLE_SECONDS, 0 } };
    if (timerfd_settime(timer, 0, &interval, NULL) < 0 || toolkit_window_add_source(task_manager->window, &(toolkit_source_t){ timer, sample_ready, task_manager }) < 0) {
        close(timer);
        return -1;
    }
    return timer;
}

int main(int argc, char **argv) {
    static task_manager_t task_manager = { .selected_row = -1, .sort = SORT_CPU, .descending = 1 };
    if (applications_load(&task_manager.applications) < 0) return 1;
    task_manager.window = toolkit_window_create(&(toolkit_window_options_t){
        .title = "Task Manager", .handlers = { task_manager_draw, task_manager_key, &task_manager }, .app_id = "ocarina-task-manager" });
    if (!task_manager.window) {
        fprintf(stderr, "[task manager] no Wayland compositor\n");
        return 1;
    }
    toolkit_window_follow_accessibility(task_manager.window);
    if (argc > 1 && strcmp(argv[1], pages[PAGE_PERFORMANCE].argument) == 0) task_manager.page = PAGE_PERFORMANCE;
    if (sampling_update(&task_manager.sampling) < 0) fprintf(stderr, "[task manager] /proc cannot be read\n");
    processes_rebuild(&task_manager);
    int timer = sampling_start(&task_manager);
    if (timer < 0) fprintf(stderr, "[task manager] no timer: the numbers will not update\n");
    printf("[task manager] showing %s, %d processes\n", pages[task_manager.page].argument, task_manager.sampling.count);
    fflush(stdout);
    int result = toolkit_window_run(task_manager.window);
    if (timer >= 0) close(timer);
    sampling_free(&task_manager.sampling);
    free(task_manager.rows);
    applications_free(&task_manager.applications);
    return result;
}
