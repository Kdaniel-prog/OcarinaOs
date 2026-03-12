#pragma once
#include <stdint.h>

void kbd_init(void);
int  kbd_poll(void);    /* returns char or -1 if buffer empty (non-blocking) */
int  kbd_getc(void);    /* blocks (hlt) until a key is available             */

/* Special key codes (non-ASCII, returned by kbd_poll/kbd_getc) */
#define KBD_KEY_F1   0xE1
#define KBD_KEY_F2   0xE2
#define KBD_KEY_F3   0xE3
#define KBD_KEY_F4   0xE4
#define KBD_KEY_F5   0xE5
#define KBD_KEY_F6   0xE6
#define KBD_KEY_F7   0xE7
#define KBD_KEY_F8   0xE8
#define KBD_KEY_F9   0xE9
