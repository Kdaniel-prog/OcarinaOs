/*
 * kbd.h — OcarinaOs PS/2 keyboard driver
 */
#pragma once
#include <stdint.h>

void keyboard_initialize(void);   /* install the IRQ1 handler and route IRQ1 through the IOAPIC */
int  kbd_poll(void);    /* returns char or -1 if buffer empty (non-blocking) */
int  kbd_getc(void);    /* sleeps on a wait queue until a key is available   */

/* Feeds one scancode set 1 byte (0xE0 prefix allowed) from any keyboard source, PS/2 or USB HID. */
void keyboard_process_scancode(uint8_t scancode);

/* Modifier state */
int kbd_ctrl_held (void);
int kbd_shift_held(void);
int kbd_altgr_held(void);   /* Right Alt / AltGr */
int kbd_key_held(uint8_t scancode); /* 1 if the scancode is currently pressed */

/* Common scancodes for kbd_key_held() */
#define KBD_SC_BACKSPACE  0x0E
#define KBD_SC_LEFT       0x4B   /* extended — not tracked */
#define KBD_SC_RIGHT      0x4D   /* extended — not tracked */

/* F2 → firmware setup callback.
 * The boot flow sets it to its firmware-setup request and it fires
 * from the keyboard IRQ whenever F2 is pressed — works from boot,
 * splash screen, desktop, or shell. */
extern void (*kbd_f2_callback)(void);

/* Special key codes returned by kbd_poll / kbd_getc */
#define KBD_KEY_F1   0xE1
#define KBD_KEY_F2   0xE2
#define KBD_KEY_F3   0xE3
#define KBD_KEY_F4   0xE4
#define KBD_KEY_F5   0xE5
#define KBD_KEY_F6   0xE6
#define KBD_KEY_F7   0xE7
#define KBD_KEY_F8   0xE8
#define KBD_KEY_F9   0xE9
#define KBD_KEY_F10  0xEA
#define KBD_KEY_F11  0xEB
#define KBD_KEY_F12  0xEC

/* Windows / Super key */
#define KBD_KEY_WIN  0xED

/* Control codes */
#define KBD_CTRL_C   0x03
#define KBD_CTRL_D   0x04
#define KBD_CTRL_L   0x0C
#define KBD_CTRL_Z   0x1A