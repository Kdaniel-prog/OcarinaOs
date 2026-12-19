/* distribution/desktop/shell/taskbar/start_menu/start_menu.h — the Start menu: search, pinned programs, all programs, recent files and power (docs/desktop/shell.md#start-menu). */
#pragma once
#include "applications/applications.h"
#include "clock_format/clock_format.h"
#include <time.h>

#define START_SEARCH_CAPACITY 128
#define START_RECENT_LIMIT    6
#define START_PINNED_LIMIT    18
#define START_PATH_CAPACITY   320
#define START_DEFAULT_PINNED  "ocarina-files ocarina-settings ocarina-task-manager"

typedef struct taskbar taskbar_t;

typedef enum {
    START_VIEW_PINNED,                     /* pinned programs and recent files */
    START_VIEW_ALL,                        /* every program, A to Z */
} start_view_t;

typedef struct {
    char   path[START_PATH_CAPACITY];
    time_t modified;
} start_recent_t;

typedef struct {
    int            open;
    int            fresh;                  /* opened since the last frame: the search field takes the focus */
    int            power_open;             /* the Sleep, Shut down, Restart list */
    start_view_t   view;
    char           search[START_SEARCH_CAPACITY];
    float          scroll;
    start_recent_t recent[START_RECENT_LIMIT];   /* newest first */
    int            recent_count;
    char           pinned[START_PINNED_LIMIT][APPLICATION_ID_CAPACITY];
    int            pinned_count;
    clock_format_t clock;                  /* for the recent files' dates */
    toolkit_menu_state_t menu;             /* a program's Pin to Start and Pin to taskbar menu */
    char           menu_app_id[APPLICATION_ID_CAPACITY];
} start_menu_t;

/* Grows the taskbar over the screen and takes the keyboard. */
void start_menu_open(taskbar_t *taskbar);
void start_menu_close(taskbar_t *taskbar);
void start_menu_toggle(taskbar_t *taskbar);
/* Draws the open menu above the taskbar row (a click beside it closes it). */
void start_menu_draw(toolkit_canvas_t *canvas, taskbar_t *taskbar);
/* Esc, the Windows key and Enter in the search field; returns 1 when used. */
int  start_menu_key(taskbar_t *taskbar, const toolkit_key_t *key);
