#pragma once
#include <stdint.h>

/* Terminal grid dimensions */
#define TERM_COLS    70
#define TERM_ROWS    32
#define TERM_PAD      4     /* pixel padding inside window client area */

/* Derived window size (FB_CHAR_W=9, WM_TITLE_H=18) */
#define TERM_WIN_W   (TERM_COLS * 9 + TERM_PAD * 2)   /* 638 */
#define TERM_WIN_H   (TERM_ROWS * 9 + TERM_PAD * 2 + 18) /* 314 */

/* Open the terminal window at (x, y) and initialise the buffer. */
void term_init(int x, int y);

/* fb_char_hook  – routes all fb_putc() output here.
 * '\f' (form feed) is treated as "clear terminal". */
void term_putc(char c);

/* fb_color_hook – keeps per-character foreground colour. */
void term_color(uint32_t fg, uint32_t bg);
