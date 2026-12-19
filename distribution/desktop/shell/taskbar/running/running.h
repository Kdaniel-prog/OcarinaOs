/* distribution/desktop/shell/taskbar/running/running.h — the open windows the taskbar shows, from zwlr_foreign_toplevel_management_v1 (docs/desktop/shell.md#taskbar). */
#pragma once
#include "toolkit.h"
#include <stdint.h>

#define RUNNING_LIMIT          32
#define RUNNING_TEXT_CAPACITY  128

struct zwlr_foreign_toplevel_handle_v1;
struct zwlr_foreign_toplevel_manager_v1;
struct wl_seat;
typedef struct running_list running_list_t;

typedef struct {
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    running_list_t *list;
    char     title[RUNNING_TEXT_CAPACITY];
    char     app_id[RUNNING_TEXT_CAPACITY];
    int      activated, minimized;
    uint32_t activated_order;              /* larger: activated more recently */
} running_window_t;

struct running_list {
    struct zwlr_foreign_toplevel_manager_v1 *manager;
    struct wl_seat     *seat;
    running_window_t   *windows[RUNNING_LIMIT];   /* in the order they opened */
    int                 count;
    uint32_t            activations;
    toolkit_window_t   *window;            /* drawn again when the list changes */
};

/* Binds the window list on the toolkit window's connection; 0, or -1 when the compositor does not offer it. */
int  running_initialize(running_list_t *list, toolkit_window_t *window);
/* The program's most recently used window, or NULL when none is open. */
running_window_t *running_latest(running_list_t *list, const char *app_id);
int  running_count(const running_list_t *list, const char *app_id);
void running_activate(running_window_t *window);
void running_minimize(running_window_t *window);
void running_close(running_window_t *window);
