#pragma once
#include <stdint.h>

/* ── Framebuffer text console ─────────────────────────────────────
 * Mirrors all output to a linear 32-bpp framebuffer (Limine).
 * Call fb_init() once; after that serial_putc() writes here too.
 * ──────────────────────────────────────────────────────────────── */

/* Initialise with Limine framebuffer fields. No-op if bpp != 32. */
void fb_init(void *addr, uint64_t width, uint64_t height,
             uint64_t pitch, uint16_t bpp);

/* Output one character (handles \n, \r, wrapping, scrolling). */
void fb_putc(char c);

/* Output a NUL-terminated string. */
void fb_puts(const char *s);

/* Change foreground / background colour (0x00RRGGBB, XRGB). */
void fb_set_color(uint32_t fg, uint32_t bg);

/* Panic and recovery console: drop the hooks, unmute, clear the screen in background. */
void fb_console_takeover(uint32_t foreground, uint32_t background);

/* Fill screen with current background colour and reset cursor. */
void fb_clear(void);

/* Draw a character/string at an arbitrary pixel position (no cursor move). */
void fb_draw_char_at(int x, int y, char c, uint32_t fg, uint32_t bg);
void fb_draw_str_at (int x, int y, const char *s, uint32_t fg, uint32_t bg);

/* Raw framebuffer info – for the gfx layer. */
uint8_t  *fb_get_base(void);
uint64_t  fb_get_width(void);
uint64_t  fb_get_height(void);
uint64_t  fb_get_pitch(void);

/* Character cell dimensions (exported for terminal sizing). */
#define FB_CHAR_W  9
#define FB_CHAR_H  9

/* ── Desktop mode hooks ──────────────────────────────────────────────
 * When a char hook is set, fb_putc routes all output to that function
 * instead of the text console.  fb_set_color similarly routes to the
 * color hook so callers retain color semantics without knowing about
 * the underlying terminal implementation.
 * fb_clear() sends '\f' through the char hook so the terminal can
 * clear itself when the user runs the 'clear' shell command.
 * ──────────────────────────────────────────────────────────────────── */
void fb_set_silent    (int silent);                         /* 1 = suppress text console */
void fb_set_char_hook (void (*fn)(char c));                 /* redirect putc            */
void fb_set_color_hook(void (*fn)(uint32_t fg, uint32_t bg)); /* redirect set_color     */

/* Colours used by the boot banner (also available to main.c). */
#define FB_COL_BG      0x0E0E1A   /* dark navy                 */
#define FB_COL_FG      0xD0D0D0   /* light grey (default text) */
#define FB_COL_CYAN    0x00D4FF   /* subsystem headers / title */
#define FB_COL_GREEN   0x33CC55   /* [OK] / success            */
#define FB_COL_YELLOW  0xFFCC00   /* warnings                  */
#define FB_COL_RED     0xFF4444   /* errors                    */
#define FB_COL_GREY    0x666677   /* separator lines           */
