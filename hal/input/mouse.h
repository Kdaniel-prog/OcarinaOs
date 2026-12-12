#pragma once
#include <stdint.h>

/* PS/2 mouse driver (IRQ12, scancode set 1, 3-byte packets). */

void    mouse_init(void);            /* configure PS/2, install IDT gate, draw cursor; IRQ12 stays masked */
void    mouse_irq_enable(void);      /* unmask IRQ12 on master + slave PIC        */
void    mouse_irq_c(void);           /* called from irq12_handler (irq.asm)       */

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