/*
 * setup_wizard.h — OcarinaOs First-Run Setup Wizard  (Phase 15)
 *
 * Shown once on first boot before the desktop starts.
 * Collects: username, keyboard layout, date & time.
 */
#pragma once
#include <stdint.h>

/* ── User configuration collected by the wizard ───────────────────────────── */
typedef struct {
    char username[64];   /* chosen username                                   */
    char kbd_layout[8];  /* "us" / "hu" / "de" / "fr"                        */
    int  year, month, day;
    int  hour, minute;
    int  completed;      /* 1 = wizard finished successfully                  */
} user_config_t;

/* Global config — readable by desktop, shell, etc. after wizard completes   */
extern user_config_t g_user_config;

/* Run the full setup wizard (blocks until the user clicks "Start OcarinaOs") */
void setup_wizard_run(void);
