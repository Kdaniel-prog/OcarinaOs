/*
 * kernel/gui/ui_scale.c — Resolution-independent UI scaling
 */

#include "ui_scale.h"

int g_ui_sh = 720;  /* safe default until ui_scale_init() is called */
int g_ui_sw = 1280;

void ui_scale_init(int sw, int sh){
    g_ui_sw = (sw > 0) ? sw : 1280;
    g_ui_sh = (sh > 0) ? sh : 720;
}
