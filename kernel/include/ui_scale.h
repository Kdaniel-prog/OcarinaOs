#pragma once
/*
 * kernel/include/ui_scale.h — Resolution-independent UI scaling
 *
 * Baseline: 1280×720.  All pixel constants in UI code are written for 720p.
 * ui_dp(px) scales them linearly to whatever the actual screen height is.
 *
 * Call ui_scale_init(screen_w, screen_h) once after fb_init().
 */

extern int g_ui_sh;   /* actual screen height — set by ui_scale_init */
extern int g_ui_sw;   /* actual screen width  — set by ui_scale_init */

void ui_scale_init(int sw, int sh);

/* Scale a 720p-baseline pixel value to the actual screen height */
static inline int ui_dp(int px){ return px * g_ui_sh / 720; }
