#pragma once
#include "../../wm/wm.h"

/* Open or restore the Terminal window. Returns window ptr or NULL. */
wm_window_t *app_terminal_launch(int screen_w, int screen_h, int taskbar_h);
