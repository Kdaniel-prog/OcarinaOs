/*
 * kernel/apps/disk/disk.c — Disk & Partition Manager
 *
 * Thin wrapper: delegates to the existing partmgr implementation.
 * Returns the WM window pointer so desktop can track it.
 */

#include "disk.h"
#include "../../kernel/desktop/partmgr.h"
#include "../../wm/wm.h"
#include <stddef.h>

static wm_window_t *g_win = NULL;

static void disk_on_close(void *ud){ (void)ud; g_win = NULL; }

wm_window_t *app_disk_launch(int sw, int sh, int tbh){
    (void)sw; (void)sh; (void)tbh;
    if(g_win && g_win->visible){ wm_restore(g_win); wm_raise(g_win); return g_win; }

    int id = app_open_partmgr();
    if(id < 0) return NULL;

    /* Find the window just opened (it will be the last one added) */
    int count = 0;
    wm_window_t **all = wm_get_all(&count);
    for(int i = count-1; i >= 0; i--){
        if(all[i] && all[i]->id == id){
            g_win = all[i];
            g_win->on_close = disk_on_close;
            return g_win;
        }
    }
    return NULL;
}
