/* distribution/desktop/shell/taskbar/main.c — ocarina-taskbar: a layer surface along the bottom edge (docs/desktop/shell.md#taskbar). */
#include "taskbar/taskbar.h"
#include <signal.h>
#include <stdio.h>

#define TASKBAR_LOGO_PATH       "/usr/share/ocarina/ocarina-logo.image"
#define TASKBAR_DEFAULT_PINNED  "ocarina-files ocarina-settings ocarina-task-manager ocarina-recycle-bin"

static void taskbar_draw(toolkit_canvas_t *canvas, void *context) {
    taskbar_t *taskbar = context;
    if (!taskbar->start.open && !taskbar->search.open && !taskbar->menu.open)
        toolkit_input_area(canvas, &(toolkit_rectangle_t){ 0, toolkit_canvas_height(canvas) - TASKBAR_HEIGHT, toolkit_canvas_width(canvas), TASKBAR_HEIGHT });
    taskbar_row_draw(canvas, taskbar);
    start_menu_draw(canvas, taskbar);
    search_draw(canvas, taskbar);
    taskbar_menu_draw(canvas, taskbar);
}

static int taskbar_key(const toolkit_key_t *key, void *context) {
    taskbar_t *taskbar = context;
    if (toolkit_menu_key(&taskbar->menu, key)) { taskbar_expand(taskbar, 0); return 1; }
    return search_key(taskbar, key) || start_menu_key(taskbar, key);
}

int main(void) {
    static taskbar_t taskbar;
    signal(SIGCHLD, SIG_IGN);              /* started programs are never waited for */
    session_user_read(&taskbar.user);
    if (applications_load(&taskbar.applications) < 0) return 1;
    taskbar.pinned_count = applications_pinned_read(&taskbar.applications, "taskbar_pinned", TASKBAR_DEFAULT_PINNED, taskbar.pinned, TASKBAR_PINNED_LIMIT);
    toolkit_layer_t layer = { TOOLKIT_LAYER_TOP, TOOLKIT_ANCHOR_BOTTOM | TOOLKIT_ANCHOR_LEFT | TOOLKIT_ANCHOR_RIGHT, 0, TASKBAR_HEIGHT, TASKBAR_HEIGHT,
                              TOOLKIT_KEYBOARD_ON_DEMAND, "taskbar" };
    taskbar.window = toolkit_window_create(&(toolkit_window_options_t){
        .title = "Taskbar", .handlers = { taskbar_draw, taskbar_key, &taskbar }, .app_id = "ocarina-taskbar", .layer = &layer });
    if (!taskbar.window) {
        fprintf(stderr, "[shell] taskbar: no Wayland compositor\n");
        return 1;
    }
    toolkit_window_follow_accessibility(taskbar.window);
    taskbar.logo = toolkit_image_open(TASKBAR_LOGO_PATH);
    if (running_initialize(&taskbar.running, taskbar.window) < 0) fprintf(stderr, "[shell] taskbar: no window list, only pinned programs are shown\n");
    tray_initialize(&taskbar.tray, taskbar.window);
    taskbar_trash_watch(&taskbar);
    int result = toolkit_window_run(taskbar.window);
    applications_free(&taskbar.applications);
    return result;
}
