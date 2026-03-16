/*
 * apps.h — OcarinaOs built-in application launchers  (Phase 13)
 */
#pragma once

/* Each function opens a new WM window and returns its window id (or -1). */
int app_open_terminal(void);
int app_open_filemanager(void);
int app_open_texteditor(void);
int app_open_sysinfo(void);
int app_open_partmgr(void);