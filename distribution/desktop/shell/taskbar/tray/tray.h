/* distribution/desktop/shell/taskbar/tray/tray.h — the taskbar's right end: keyboard layout, network and the clock (docs/desktop/shell.md#tray). */
#pragma once
#include "toolkit.h"
#include "clock_format/clock_format.h"

#define TRAY_LAYOUT_CAPACITY 16

typedef enum {
    TRAY_NETWORK_NONE,                     /* no adapter, or none connected */
    TRAY_NETWORK_WIRED,
    TRAY_NETWORK_WIRELESS,
} tray_network_t;

typedef struct {
    char           layout[TRAY_LAYOUT_CAPACITY];   /* "HU" */
    tray_network_t network;
    clock_format_t clock;
    int            watch;                  /* inotify on /run/ocarina and /etc/ocarina, -1: none */
    int            netlink;                /* link and address changes, -1: none */
} tray_t;

typedef enum {
    TRAY_ACTION_NONE,
    TRAY_ACTION_KEYBOARD,                  /* open Settings at the keyboard page */
    TRAY_ACTION_NETWORK,
    TRAY_ACTION_CLOCK,
} tray_action_t;

/* Reads the state and watches for changes on the window's loop; 0 always (a missing source means a minute's delay). */
int tray_initialize(tray_t *tray, toolkit_window_t *window);
/* Draws the tray ending at right on the taskbar row; returns its left edge, and the clicked part in action. */
float tray_draw(toolkit_canvas_t *canvas, tray_t *tray, const toolkit_rectangle_t *row, tray_action_t *action);
