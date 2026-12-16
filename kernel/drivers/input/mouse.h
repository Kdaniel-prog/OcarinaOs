#pragma once
#include <stdint.h>

/* PS/2 mouse driver (IRQ12, scancode set 1, 3-byte packets). */

void    mouse_initialize(void);      /* configure the PS/2 aux port and install the IRQ12 handler, still masked */
void    mouse_irq_enable(void);      /* route IRQ12 through the IOAPIC once the cursor path is ready */

/* Shared motion path for PS/2 and USB HID mice: screen-space deltas (Y grows downwards), bit0=left bit1=right bit2=middle. */
void    mouse_process_motion(int32_t delta_x, int32_t delta_y, uint8_t buttons);

int32_t mouse_get_x(void);
int32_t mouse_get_y(void);
uint8_t mouse_get_buttons(void); /* bit0=left  bit1=right  bit2=middle  */

/* ── Callback registration ─────────────────────────────────────────────── */

/* Fired on button PRESS edge (not hold).
 * fn(x, y, pressed_bits) — called from IRQ context, keep it short.      */
void mouse_set_button_handler(void (*fn)(int x, int y, uint8_t pressed));

/* Fired on every mouse packet (move or button change).
 * fn(x, y, buttons) — buttons = currently held bitmask (bit0=left).     */
void mouse_set_move_handler(void (*fn)(int x, int y, uint8_t buttons));

/* ── Phase 12 aliases (used by desktop.c) ─────────────────────────────── */

/* Click callback: fn(x, y, buttons) — same signature as move, but fired
 * only on button PRESS edge.  Alias for mouse_set_button_handler that
 * matches the (int, int, uint8_t) signature desktop.c expects.           */
void mouse_set_click_cb(void (*fn)(int x, int y, uint8_t buttons));

/* Move callback alias — identical to mouse_set_move_handler.             */
void mouse_set_move_cb (void (*fn)(int x, int y, uint8_t buttons));