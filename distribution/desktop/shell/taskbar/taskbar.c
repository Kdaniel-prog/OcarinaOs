/* distribution/desktop/shell/taskbar/taskbar.c — the taskbar row of docs/design/desktop-mockup.png: Start, search, programs and tray. */
#include "taskbar/taskbar.h"
#include "trash/trash.h"
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#define TASKBAR_FILL          0xEB26262Au   /* surface_acrylic, denser because nothing blurs behind it */
#define BUTTON_SIZE           44.0f         /* .taskbar-button */
#define BUTTON_GAP            4.0f
#define BUTTON_RADIUS         4.0f
#define BUTTON_ICON_SIZE      24.0f
#define BUTTON_LIT            0x12FFFFFFu
#define BUTTON_HOVER          0x0DFFFFFFu
#define RUNNING_MARK_WIDTH    6.0f
#define ACTIVE_MARK_WIDTH     16.0f
#define MARK_HEIGHT           3.0f
#define MARK_BOTTOM           2.0f
#define SEARCH_WIDTH          200.0f        /* .taskbar-search */
#define SEARCH_HEIGHT         34.0f
#define SEARCH_MARGIN         4.0f
#define SEARCH_PADDING        14.0f
#define SEARCH_ICON_SIZE      16.0f
#define SEARCH_TEXT_SIZE      14.0f
#define TRAY_CLEARANCE        12.0f
#define BUTTON_LIMIT          (TASKBAR_PINNED_LIMIT + RUNNING_LIMIT)
#define TASK_MANAGER_ID       "ocarina-task-manager"
#define RECYCLE_BIN_ID        "ocarina-recycle-bin"
#define EVENT_BUFFER_SIZE     4096

/* One program button: a pinned program, or the windows of a program that is not pinned. */
typedef struct {
    const application_t *application;      /* NULL: a program without a desktop entry */
    const char          *app_id;
    const char          *title;            /* the window title, for a program without a desktop entry */
} taskbar_button_t;

static int buttons_contain(const taskbar_button_t *buttons, int count, const char *app_id) {
    for (int index = 0; index < count; index++)
        if (strcmp(buttons[index].app_id, app_id) == 0) return 1;
    return 0;
}

/* The pinned programs, then every other program with an open window, in the order they opened. */
static int buttons_collect(taskbar_t *taskbar, taskbar_button_t *buttons) {
    int count = 0;
    for (int index = 0; index < taskbar->pinned_count; index++) {
        const application_t *application = applications_find(&taskbar->applications, taskbar->pinned[index]);
        if (application) buttons[count++] = (taskbar_button_t){ application, application->id, application->name };
    }
    for (int index = 0; index < taskbar->running.count && count < BUTTON_LIMIT; index++) {
        const running_window_t *window = taskbar->running.windows[index];
        if (buttons_contain(buttons, count, window->app_id)) continue;
        const application_t *application = applications_find(&taskbar->applications, window->app_id);
        buttons[count++] = (taskbar_button_t){ application, window->app_id, application ? application->name : window->title };
    }
    return count;
}

/* A click starts the program, brings its window forward, or minimizes it when it already is in front. */
static void button_activated(taskbar_t *taskbar, const taskbar_button_t *button) {
    running_window_t *window = running_latest(&taskbar->running, button->app_id);
    if (!window) { if (button->application) application_launch(button->application, NULL); }
    else if (window->activated && !window->minimized) running_minimize(window);
    else running_activate(window);
}

static void menu_open(toolkit_canvas_t *canvas, taskbar_t *taskbar, const char *app_id, const toolkit_rectangle_t *anchor) {
    float x, y;
    toolkit_pointer_position(canvas, &x, &y);
    if (taskbar->start.open) start_menu_close(taskbar);
    search_close(taskbar);
    snprintf(taskbar->menu_app_id, sizeof(taskbar->menu_app_id), "%s", app_id);
    toolkit_menu_open(&taskbar->menu, x >= 0 ? x : anchor->x, 0);
    taskbar_expand(taskbar, 1);
}

static void button_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const taskbar_button_t *button, const toolkit_rectangle_t *area) {
    int windows = running_count(&taskbar->running, button->app_id);
    running_window_t *latest = windows ? running_latest(&taskbar->running, button->app_id) : NULL;
    int active = latest && latest->activated && !latest->minimized;
    char name[160];
    if (windows) snprintf(name, sizeof(name), "%s, %d %s open", button->title, windows, windows == 1 ? "window" : "windows");
    else snprintf(name, sizeof(name), "%s", button->title);
    toolkit_next(canvas, &(toolkit_next_t){ name, 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_color_t fill = (active || (state & TOOLKIT_PRESSED)) ? BUTTON_LIT : (state & TOOLKIT_HOVERED) ? BUTTON_HOVER : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, BUTTON_RADIUS, fill, NULL, 0, 0 });
    float inset = (BUTTON_SIZE - BUTTON_ICON_SIZE) / 2;
    toolkit_rectangle_t icon = { area->x + inset, area->y + inset, BUTTON_ICON_SIZE, BUTTON_ICON_SIZE };
    if (taskbar->trash_full && strcmp(button->app_id, RECYCLE_BIN_ID) == 0)
        toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_bin_recycle_full_24_regular", icon, TOOLKIT_COLOR_TEXT_PRIMARY });
    else application_icon_draw(canvas, button->application, &icon);
    if (windows) {
        float width = active ? ACTIVE_MARK_WIDTH : RUNNING_MARK_WIDTH;
        toolkit_draw_box(canvas, &(toolkit_box_t){ { area->x + (area->width - width) / 2, area->y + area->height - MARK_BOTTOM - MARK_HEIGHT, width, MARK_HEIGHT },
                                                   MARK_HEIGHT / 2, active ? TOOLKIT_COLOR_ACCENT : TOOLKIT_COLOR_TEXT_TERTIARY, NULL, 0, 0 });
    }
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, BUTTON_RADIUS);
    if (state & TOOLKIT_ACTIVATED) button_activated(taskbar, button);
    if (state & TOOLKIT_SECONDARY) menu_open(canvas, taskbar, button->app_id, area);
}

static void start_button_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *area) {
    toolkit_next(canvas, &(toolkit_next_t){ "Start", 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_color_t fill = (taskbar->start.open || (state & TOOLKIT_PRESSED)) ? BUTTON_LIT : (state & TOOLKIT_HOVERED) ? BUTTON_HOVER : 0;
    if (fill) toolkit_draw_box(canvas, &(toolkit_box_t){ *area, BUTTON_RADIUS, fill, NULL, 0, 0 });
    float inset = (BUTTON_SIZE - BUTTON_ICON_SIZE) / 2;
    toolkit_rectangle_t logo = { area->x + inset, area->y + inset, BUTTON_ICON_SIZE, BUTTON_ICON_SIZE };
    if (taskbar->logo) toolkit_draw_image(canvas, taskbar->logo, &logo);
    else toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_apps_24_regular", logo, TOOLKIT_COLOR_ACCENT });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, BUTTON_RADIUS);
    if (state & TOOLKIT_ACTIVATED) start_menu_toggle(taskbar);
}

/* The search pill opens Start with its search field ready for typing. */
static void search_pill_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar, const toolkit_rectangle_t *area) {
    toolkit_next(canvas, &(toolkit_next_t){ "Search", 0, TOOLKIT_ROLE_BUTTON });
    uint32_t state = toolkit_region(canvas, &(toolkit_region_t){ *area, TOOLKIT_REGION_FOCUSABLE, NULL, 0 });
    toolkit_draw_box(canvas, &(toolkit_box_t){ *area, area->height / 2, (state & TOOLKIT_HOVERED) ? TOOLKIT_COLOR_CONTROL_HOVER : BUTTON_LIT, NULL,
                                               TOOLKIT_COLOR_STROKE_SUBTLE, 1 });
    float icon_y = area->y + (area->height - SEARCH_ICON_SIZE) / 2, text_x = area->x + SEARCH_PADDING + SEARCH_ICON_SIZE + SEARCH_PADDING * 0.7f;
    toolkit_draw_icon(canvas, &(toolkit_icon_t){ "ic_fluent_search_20_regular", { area->x + SEARCH_PADDING, icon_y, SEARCH_ICON_SIZE, SEARCH_ICON_SIZE },
                                                 TOOLKIT_COLOR_TEXT_SECONDARY });
    toolkit_draw_text_fitted(canvas, &(toolkit_text_t){ "Search", text_x, area->y + (area->height - toolkit_text_line_height(canvas, SEARCH_TEXT_SIZE)) / 2,
                                                         SEARCH_TEXT_SIZE, TOOLKIT_WEIGHT_REGULAR, TOOLKIT_COLOR_TEXT_SECONDARY,
                                                         area->x + area->width - SEARCH_PADDING - text_x });
    if (state & TOOLKIT_FOCUSED) toolkit_draw_focus_ring(canvas, area, area->height / 2);
    if (state & TOOLKIT_ACTIVATED) search_toggle(taskbar);
}

void taskbar_expand(taskbar_t *taskbar, int expanded) {
    float screen_width, screen_height;
    toolkit_screen_size(taskbar->window, &screen_width, &screen_height);
    toolkit_window_set_layer_size(taskbar->window, 0, expanded ? screen_height : TASKBAR_HEIGHT);
    toolkit_window_set_keyboard(taskbar->window, expanded ? TOOLKIT_KEYBOARD_EXCLUSIVE : TOOLKIT_KEYBOARD_ON_DEMAND);
    toolkit_window_redraw(taskbar->window);
}

int taskbar_pinned(taskbar_t *taskbar, const char *app_id) {
    return applications_pinned_index(taskbar->pinned, taskbar->pinned_count, app_id) >= 0;
}

void taskbar_pin_toggle(taskbar_t *taskbar, const char *app_id) {
    applications_pin_toggle(taskbar->pinned, &taskbar->pinned_count, TASKBAR_PINNED_LIMIT, app_id);
    if (applications_pinned_write("taskbar_pinned", taskbar->pinned, taskbar->pinned_count) < 0)
        fprintf(stderr, "[shell] taskbar: cannot save %s\n", SHELL_SETTINGS_FILE);
}

static void windows_close(taskbar_t *taskbar, const char *app_id) {
    for (int index = 0; index < taskbar->running.count; index++)
        if (strcmp(taskbar->running.windows[index]->app_id, app_id) == 0) running_close(taskbar->running.windows[index]);
}

typedef enum { MENU_ACTION_LAUNCH, MENU_ACTION_PIN, MENU_ACTION_CLOSE, MENU_ACTION_TASK_MANAGER } menu_action_t;

/* A program's menu: start another window, pin or unpin, close its windows; the taskbar's own menu opens Task Manager. */
static int menu_items(taskbar_t *taskbar, toolkit_menu_item_t *items, menu_action_t *actions) {
    int count = 0;
    if (!taskbar->menu_app_id[0]) {
        if (applications_find(&taskbar->applications, TASK_MANAGER_ID)) {
            items[count] = (toolkit_menu_item_t){ "ic_fluent_data_area_20_regular", "Task Manager", NULL, 0, 0 };
            actions[count++] = MENU_ACTION_TASK_MANAGER;
        }
        return count;
    }
    const application_t *application = applications_find(&taskbar->applications, taskbar->menu_app_id);
    if (application) {
        items[count] = (toolkit_menu_item_t){ "ic_fluent_open_20_regular", application->name, NULL, 0, 0 };
        actions[count++] = MENU_ACTION_LAUNCH;
        int pinned = taskbar_pinned(taskbar, application->id);
        items[count] = (toolkit_menu_item_t){ pinned ? "ic_fluent_pin_off_20_regular" : "ic_fluent_pin_20_regular", pinned ? "Unpin from taskbar" : "Pin to taskbar",
                                              NULL, 0, !pinned && taskbar->pinned_count >= TASKBAR_PINNED_LIMIT };
        actions[count++] = MENU_ACTION_PIN;
    }
    int windows = running_count(&taskbar->running, taskbar->menu_app_id);
    if (windows) {
        items[count] = (toolkit_menu_item_t){ "ic_fluent_dismiss_20_regular", windows == 1 ? "Close window" : "Close all windows", NULL, count > 0, 0 };
        actions[count++] = MENU_ACTION_CLOSE;
    }
    return count;
}

void taskbar_menu_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar) {
    if (!taskbar->menu.open) return;
    toolkit_menu_item_t items[4];
    menu_action_t actions[4];
    int count = menu_items(taskbar, items, actions);
    if (count == 0) { taskbar->menu.open = 0; taskbar_expand(taskbar, 0); return; }
    if (toolkit_canvas_height(canvas) <= TASKBAR_HEIGHT) return;   /* not grown yet */
    taskbar->menu.y = toolkit_canvas_height(canvas) - TASKBAR_HEIGHT;   /* the canvas grows after the menu opened: it rises from the row */
    int chosen = toolkit_menu(canvas, &(toolkit_menu_t){ &taskbar->menu, items, count });
    if (chosen == 0 && actions[0] == MENU_ACTION_TASK_MANAGER) applications_launch_id(&taskbar->applications, TASK_MANAGER_ID, NULL);
    else if (chosen >= 0 && actions[chosen] == MENU_ACTION_LAUNCH) applications_launch_id(&taskbar->applications, taskbar->menu_app_id, NULL);
    else if (chosen >= 0 && actions[chosen] == MENU_ACTION_PIN) taskbar_pin_toggle(taskbar, taskbar->menu_app_id);
    else if (chosen >= 0 && actions[chosen] == MENU_ACTION_CLOSE) windows_close(taskbar, taskbar->menu_app_id);
    if (!taskbar->menu.open) taskbar_expand(taskbar, 0);
}

static int trash_changed(int descriptor, void *context) {
    char buffer[EVENT_BUFFER_SIZE] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (read(descriptor, buffer, sizeof(buffer)) > 0) {}
    taskbar_t *taskbar = context;
    int was_full = taskbar->trash_full;
    taskbar->trash_full = trash_has_items(taskbar->user.home);
    return taskbar->trash_full != was_full;
}

void taskbar_trash_watch(taskbar_t *taskbar) {
    char folder[TRASH_PATH_CAPACITY];
    taskbar->trash_full = trash_has_items(taskbar->user.home);
    if (trash_files_folder(taskbar->user.home, folder, sizeof(folder)) < 0) return;
    int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch < 0) return;
    if (inotify_add_watch(watch, folder, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO) < 0 ||
        toolkit_window_add_source(taskbar->window, &(toolkit_source_t){ watch, trash_changed, taskbar }) < 0) close(watch);
}

void taskbar_settings_open(taskbar_t *taskbar, const char *page) {
    applications_launch_id(&taskbar->applications, "ocarina-settings", page);
}

void taskbar_row_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar) {
    float width = toolkit_canvas_width(canvas);
    toolkit_rectangle_t row = { 0, toolkit_canvas_height(canvas) - TASKBAR_HEIGHT, width, TASKBAR_HEIGHT };
    toolkit_draw_box(canvas, &(toolkit_box_t){ row, 0, TASKBAR_FILL, NULL, 0, 0 });
    if (toolkit_region(canvas, &(toolkit_region_t){ row, 0, NULL, 0 }) & TOOLKIT_SECONDARY) menu_open(canvas, taskbar, "", &row);
    toolkit_draw_box(canvas, &(toolkit_box_t){ { 0, row.y, width, 1 }, 0, TOOLKIT_COLOR_STROKE_SUBTLE, NULL, 0, 0 });
    tray_action_t action;
    float tray_left = tray_draw(canvas, &taskbar->tray, &row, &action);
    if (action == TRAY_ACTION_KEYBOARD) taskbar_settings_open(taskbar, "keyboard");
    else if (action == TRAY_ACTION_NETWORK) taskbar_settings_open(taskbar, "network");
    else if (action == TRAY_ACTION_CLOCK) taskbar_settings_open(taskbar, "date-time");
    taskbar_button_t buttons[BUTTON_LIMIT];
    int count = buttons_collect(taskbar, buttons);
    float search = SEARCH_WIDTH + 2 * SEARCH_MARGIN, group = BUTTON_SIZE + count * (BUTTON_SIZE + BUTTON_GAP);
    /* On a narrow screen the search pill goes first (Start searches too), then the group moves left of the tray. */
    if ((width + group + search) / 2 > tray_left - TRAY_CLEARANCE) search = 0;
    float x = (width - group - search) / 2;
    if (x + group + search > tray_left - TRAY_CLEARANCE) x = tray_left - TRAY_CLEARANCE - group - search;
    if (x < BUTTON_GAP) x = BUTTON_GAP;
    float top = row.y + (TASKBAR_HEIGHT - BUTTON_SIZE) / 2;
    start_button_draw(canvas, taskbar, &(toolkit_rectangle_t){ x, top, BUTTON_SIZE, BUTTON_SIZE });
    x += BUTTON_SIZE + BUTTON_GAP;
    if (search > 0) {
        search_pill_draw(canvas, taskbar, &(toolkit_rectangle_t){ x + SEARCH_MARGIN, row.y + (TASKBAR_HEIGHT - SEARCH_HEIGHT) / 2, SEARCH_WIDTH, SEARCH_HEIGHT });
        x += search;
    }
    for (int index = 0; index < count && x + BUTTON_SIZE <= tray_left; index++, x += BUTTON_SIZE + BUTTON_GAP)
        button_draw(canvas, taskbar, &buttons[index], &(toolkit_rectangle_t){ x, top, BUTTON_SIZE, BUTTON_SIZE });
}
