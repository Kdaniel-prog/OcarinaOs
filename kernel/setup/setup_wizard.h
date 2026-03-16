/*
 * kernel/setup/setup_wizard.h — OcarinaOs First-Run Setup Wizard
 *
 * Call setup_wizard_run() once from boot_flow.c after the splash screen.
 * Returns when the user clicks "Start OcarinaOs" on the final page.
 *
 * The wizard only covers the 6 steps that are safe before input devices
 * are confirmed working:
 *
 *   0  Welcome      — overview + reminder that Wi-Fi/BT/LAN are in the tray
 *   1  Account      — username (required) + optional password
 *   2  Keyboard     — 4-layout card grid (US/HU/DE/FR)
 *   3  Date & Time  — 5 spinners
 *   4  Sound        — output device list + volume/mic sliders
 *   5  Done         — summary card + "Start OcarinaOs" button
 *
 * Wi-Fi, Bluetooth, and LAN are handled by the taskbar tray (taskbar.c)
 * which is active throughout the wizard — this ensures the user can pair
 * a Bluetooth keyboard/mouse before the wizard asks for text input.
 */

#pragma once

/* Persistent configuration written by the wizard */
typedef struct {
    char username[64];
    char language[16];      /* "en" | "hu" | "de" | "fr"       */
    char kbd_layout[8];     /* "us" | "hu" | "de" | "fr"       */
    int  year, month, day;
    int  hour, minute;
    int  sound_vol;         /* 0-100                            */
    int  sound_mute;
    int  sound_skip;
    int      disk_idx;          /* disk selected for install (-1 = none)      */
    int      part_idx;          /* partition selected for install (-1 = none) */
    unsigned part_lba;          /* first LBA of chosen partition (0 = none)   */
    int      format_disk;       /* 1 = format disk on install                 */
    int      completed;         /* 1 after wizard finishes          */
} wz_config_t;

extern wz_config_t g_wz_config;

void setup_wizard_run(void);