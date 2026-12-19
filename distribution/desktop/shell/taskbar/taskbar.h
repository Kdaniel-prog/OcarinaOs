/* distribution/desktop/shell/taskbar/taskbar.h — ocarina-taskbar: the taskbar with its Start menu and tray (docs/desktop/shell.md#taskbar). */
#pragma once
#include "applications/applications.h"
#include "session/session.h"
#include "taskbar/running/running.h"
#include "taskbar/search/search.h"
#include "taskbar/start_menu/start_menu.h"
#include "taskbar/tray/tray.h"

#define TASKBAR_HEIGHT        48.0f        /* .taskbar in docs/design/mockups.css */
#define TASKBAR_PINNED_LIMIT  12

typedef struct taskbar {
    toolkit_window_t   *window;
    toolkit_image_t    *logo;               /* the Start button */
    application_list_t  applications;
    session_user_t      user;
    running_list_t      running;
    tray_t              tray;
    start_menu_t        start;
    search_t            search;
    char                pinned[TASKBAR_PINNED_LIMIT][APPLICATION_ID_CAPACITY];
    int                 pinned_count;
    int                 trash_full;         /* the Recycle Bin button shows the full bin */
    toolkit_menu_state_t menu;              /* a program button's menu, or the taskbar's own */
    char                menu_app_id[APPLICATION_ID_CAPACITY];   /* empty: the taskbar's own menu */
} taskbar_t;

/* The taskbar row along the bottom of the canvas. */
void taskbar_row_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar);
/* Grows the taskbar over the screen with the keyboard (for Start or a menu), or shrinks it back to its row. */
void taskbar_expand(taskbar_t *taskbar, int expanded);
/* The open program or taskbar menu, drawn over everything else. */
void taskbar_menu_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar);
/* Whether the program has a button of its own on the taskbar. */
int  taskbar_pinned(taskbar_t *taskbar, const char *app_id);
/* Pins the program at the end of the row, or unpins it, and saves the row in shell.conf. */
void taskbar_pin_toggle(taskbar_t *taskbar, const char *app_id);
/* Follows the Recycle Bin with inotify, so its pinned button turns full and empty at once (docs/desktop/ui-design.md). */
void taskbar_trash_watch(taskbar_t *taskbar);
/* Opens a Settings page ("keyboard", "network", "date-time") in the Settings program. */
void taskbar_settings_open(taskbar_t *taskbar, const char *page);
