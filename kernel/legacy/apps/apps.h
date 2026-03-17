/*
 * kernel/apps/apps.h — OcarinaOs application registry
 *
 * Each app exposes a launch function returning the WM window pointer.
 * The desktop registers on_close_notify on the window to track running apps.
 */
#pragma once
#include "../wm/wm.h"
#include <stdint.h>

typedef struct {
    const char  *name;
    uint32_t     icon_color;   /* dot color in taskbar / search */
    /* launch: open or restore the app window.
     * screen_w/h are full screen dimensions, taskbar_h is reserved strip. */
    wm_window_t *(*launch)(int screen_w, int screen_h, int taskbar_h);
} app_def_t;

/* Apps */
wm_window_t *app_terminal_launch(int sw, int sh, int tbh);
wm_window_t *app_brave_launch   (int sw, int sh, int tbh);
wm_window_t *app_disk_launch    (int sw, int sh, int tbh);

#define APP_COUNT  3
extern const app_def_t g_apps[APP_COUNT];
