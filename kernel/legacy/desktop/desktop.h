/*
 * desktop.h — OcarinaOs desktop environment public API
 */
#pragma once

/* Start the graphical desktop (draws bg, taskbar, opens terminal, runs kshell).
 * Called from boot_flow_run() after the splash screen. Never returns. */
void desktop_start(void);