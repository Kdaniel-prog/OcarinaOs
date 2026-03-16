/*
 * kernel/desktop/taskbar.h — OcarinaOs System Taskbar  (v2)
 *
 * The taskbar is a TASKBAR_H-pixel strip anchored to the bottom of the screen.
 * It hosts:
 *   Left side  : "OcarinaOs" brand label  +  app-button region
 *   Right side : system tray (notification bell, mic, keyboard-layout indicator,
 *                LAN, Wi-Fi, Bluetooth, volume) + clock
 *
 * Each tray icon can open a popup panel.  Only one popup is live at a time;
 * clicking outside any popup closes it.
 *
 * Boot-flow integration
 * ─────────────────────
 *   1. After fb/gfx/kbd/mouse/psf init:   taskbar_init()
 *   2. After setup_wizard_run() returns:  taskbar_apply_user_config(&g_user_config)
 *   3. Every event-loop iteration:        taskbar_tick()
 *   4. On demand (resolution change etc): taskbar_draw()
 *
 * taskbar_apply_user_config() seeds the clock display from the wizard's
 * date/time values and activates the chosen keyboard layout badge.
 */

#pragma once
#include <stdint.h>
#include "../setup/setup_wizard.h"   /* wz_config_t */
#include "ui_scale.h"

/* ── Geometry ─────────────────────────────────────────────────────────────── */
/* 48px at 720p baseline — scales with screen height via ui_dp() */
#define TASKBAR_H   ui_dp(48)

/* ── Tray icon identifiers ───────────────────────────────────────────────── */
typedef enum {
    TRAY_NOTIF = 0,   /* notification bell                                    */
    TRAY_MIC,         /* microphone (opens sound popup)                       */
    TRAY_KBD,         /* keyboard-layout text badge                           */
    TRAY_LAN,         /* wired LAN                                            */
    TRAY_WIFI,        /* Wi-Fi                                                */
    TRAY_BT,          /* Bluetooth                                            */
    TRAY_VOL,         /* volume speaker (opens sound popup)                   */
    TRAY_CLOCK,       /* clock — not clickable, rightmost element             */
    TRAY_COUNT
} tray_id_t;

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

/*
 * taskbar_init()
 *   Probe HAL drivers, lay out icon positions, register mouse callbacks.
 *   Must be called after fb_init, gfx_init, mouse_init, kbd_init, psf_init.
 *   Returns 0 on success, -1 on fatal error.
 */
int  taskbar_init(void);

/*
 * taskbar_apply_user_config()
 *   Called once after setup_wizard_run() returns.
 *   Seeds the clock with the wizard's chosen date/time values and refreshes
 *   the keyboard layout badge to match g_user_config.kbd_layout.
 */
void taskbar_apply_user_config(const wz_config_t *cfg);

/*
 * taskbar_set_time()
 *   Update the displayed time (call from RTC tick or PIT callback).
 *   Only redraws the clock cell — no full repaint.
 */
void taskbar_set_time(int hour, int minute, int day, int month, int year);

/*
 * taskbar_tick()
 *   Non-blocking: poll HAL status (LAN link, Wi-Fi connected), refresh clock,
 *   redraw only dirty icon cells.
 *   Call once per event-loop iteration.
 */
void taskbar_tick(void);

/*
 * taskbar_draw()
 *   Full repaint of taskbar background, all icons, and active popup (if any).
 *   Call on first display and after any resolution / mode change.
 */
void taskbar_draw(void);

/* ── Event forwarding (optional — init registers callbacks automatically) ── */
void taskbar_handle_mouse(int x, int y, uint8_t buttons);
void taskbar_handle_key  (int c);

/* ── Popup control ───────────────────────────────────────────────────────── */
void taskbar_open_popup (tray_id_t id);   /* force-open a specific popup      */
void taskbar_close_popup(void);           /* close whatever popup is open      */
int  taskbar_popup_open (void);           /* returns 1 if any popup is visible */

/* ── Convenience ─────────────────────────────────────────────────────────── */
void taskbar_refresh_icon(tray_id_t id);  /* force-redraw one icon cell        */

/*
 * taskbar_set_repaint_cb()
 *   Register a callback invoked whenever the taskbar needs to erase a popup.
 *   The callback receives the bounding rect (x,y,w,h) that was covered and
 *   should repaint that region with whatever content lives beneath it
 *   (wizard page, desktop wallpaper, etc.).
 *
 *   Call once after taskbar_init() from setup_wizard_run() or boot_flow.c.
 *   Pass NULL to reset to the built-in fallback fill.
 */
void taskbar_set_repaint_cb(void (*cb)(int x, int y, int w, int h));

/*
 * taskbar_get_kbd_layouts(active, nactive, dflt)
 *   Copy the current keyboard layout manager state (which layouts are active
 *   and which is the default) into caller-provided arrays/ints.
 *   active[4] receives the kl[] indices (-1 = unused slot).
 *   *nactive receives the count of active layouts (1–4).
 *   *dflt receives the active[] index of the default layout.
 */
void taskbar_get_kbd_layouts(int active[4], int *nactive, int *dflt);

/* Restore keyboard layout state (called from boot config loader) */
void taskbar_set_kbd_layouts(const int active[4], int nactive, int dflt);