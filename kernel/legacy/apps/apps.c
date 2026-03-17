/*
 * kernel/apps/apps.c — app registry table
 */
#include "apps.h"

const app_def_t g_apps[APP_COUNT] = {
    { "Terminal", 0x58A6FF, app_terminal_launch },
    { "Brave",    0xFB542B, app_brave_launch    },
    { "Disk",     0xA78BFA, app_disk_launch     },
};
